/*
 * The whole of what the Wi-Fi driver's object asks of the kernel it is linked into. That object
 * (kernel/lx/build.sh in the repository: Linux's ath11k on FreeBSD's LinuxKPI headers and our
 * kernel/lx) is compiled as FreeBSD kernel code, bsd/dev/board/lx.c on this side as XNU's;
 * neither sees the other's headers, so nothing but C's own types crosses (and the station
 * boundary's, board/sta.h, which is written for both). Everything the
 * driver's side knows of locks, timers, work queues and buffers is built in kernel/lx/src on the
 * few calls here.
 *
 * Threads: the driver's code runs on threads made by lx_os_thread() and on the kernel's own
 * threads that call into it; never in an interrupt.
 */
#ifndef _SYS_HAKIOS_LX_H_
#define _SYS_HAKIOS_LX_H_

#include "sta.h"
#include "pcie.h"
#include "qrtr.h"
#include "wifi.h"

/* ---- memory ---- */
void	*lx_os_alloc(unsigned long size);			/* zeroed; NULL when there is none */
void	 lx_os_free(void *memory, unsigned long size);
/*
 * Memory the radio itself reads and writes: whole pages, zeroed, which the radio knows from
 * *address on (the machine says where: the radio sees memory through an SMMU). What either
 * side writes the other sees at once: the processor's cache is not in between, which makes
 * reading it slow. NULL when there is none; never given back.
 */
void	*lx_os_radio_memory(unsigned long size, unsigned long long *address);
void	*lx_os_map_registers(unsigned long long physical, unsigned long size);	/* never unmapped */

/* ---- PCI bus (C4); same types, return values and lifetime as C2 ----
 * Declared in wave 0; hardware bodies belong to integration (WP6).
 */
int lx_os_pcie_up(unsigned rc, struct hakios_pcie_link *link);
void lx_os_pcie_down(unsigned rc);
int lx_os_pcie_cfg_read(unsigned rc, unsigned bdf, unsigned off, unsigned size, unsigned *value);
int lx_os_pcie_cfg_write(unsigned rc, unsigned bdf, unsigned off, unsigned size, unsigned value);
int lx_os_pcie_try_read32(const volatile void *va, unsigned *value);
int lx_os_pcie_try_write32(volatile void *va, unsigned value);
/* Reserve ONE contiguous, zeroed, DMA-coherent pool, mapped at 0xa0000000
 * through SID 0x1c01. size is page-aligned, <=64 MiB. 0 or positive errno;
 * failure sets *va=NULL, *iova=0. Repeating the same request returns the same
 * pool; a different size while active returns EBUSY. lx owns suballocation,
 * never calls lx_os_free on it. Kernel owns teardown after DMA has stopped.
 * In diagnostic bypass mode reject inaccessible (>32-bit) physical memory.
 */
int lx_os_dma_pool(unsigned long size, void **va, unsigned long long *iova);
struct hakios_qrtr_link;
/* NULL detaches; otherwise installs borrowed C6 link via link_up (0/errno).
 * Detach synchronously drains callbacks, before the lx link storage is freed.
 * RX calls hakios_qrtr_receive via lx_os_qrtr_receive, avoiding an extra kernel
 * symbol family in the standalone object's imports. WP6 supplies both bodies.
 */
int lx_os_qrtr_link(const struct hakios_qrtr_link *link);
int lx_os_qrtr_receive(const struct hakios_qrtr_link *link, const void *packet, unsigned long len);
/* Same C1 wire format; name/number from sys/board/wifi.h's table. */
void lx_os_stage(unsigned n, const char *name, int ok, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

/* ---- saying things ---- */
void	 lx_os_print(const char *text);				/* for whoever looks for a fault: may be kept back */
void	 lx_os_tell(const char *text);				/* for whoever runs the machine: always said */
void	 lx_os_panic(const char *text) __attribute__((noreturn));

/* ---- time, threads, sleeping ---- */
unsigned long long lx_os_nanoseconds(void);			/* since some moment; never goes back */
unsigned long long lx_os_continuous_nanoseconds(void);		/* the same, but it goes on while the system sleeps */
void	*lx_os_thread_self(void);				/* a value that tells the kernel's threads apart */
/* a thread that runs function(argument) and ends when that returns: 0, or an errno */
int	 lx_os_thread(const char *name, void (*function)(void *), void *argument);
/*
 * One lock, and sleeping under it as with a condition variable: lx_os_sleep() is called with the
 * lock held, gives it up while asleep and has it again when it returns -- 0 when woken by
 * lx_os_wakeup() on the same address, 1 when the time (nanoseconds; 0: no limit) ran out.
 * The lock is held for a few instructions at a time and never across a call out of the layer.
 */
void	 lx_os_lock(void);
void	 lx_os_unlock(void);
int	 lx_os_sleep(const void *address, unsigned long long nanoseconds);
void	 lx_os_wakeup(const void *address);			/* everyone asleep on it */

/* ---- the rest of the machine ---- */
void	 lx_os_random(void *buffer, unsigned long size);	/* bytes nobody can guess */
/* a number given to the kernel when it was started ("wifi_lx=2"); 0 if it was not */
unsigned lx_os_option(const char *name);
/* Physical radio model: 0 WCN6750/AHB, 1 WCN6855 HW2.0/PCIe. */
unsigned lx_os_radio_model(void);
void lx_os_mhi_power(unsigned state, unsigned wake, unsigned pending, unsigned m0, unsigned m2, unsigned errors, unsigned blocked);
void lx_os_thread_slots(unsigned used, unsigned high);
void lx_thread_release(void);
/* 1 while the display is off (the layer's clocks then tick less often: STANDBY-PLAN.md), else 0 */
int	 lx_os_screen_off(void);
/* a file the driver asks for by the name Linux has for it, in place: 0, or an errno (ENOENT) */
int	 lx_os_firmware(const char *name, const void **data, unsigned long *size);
/* the processor that runs the radio's firmware: started, and up when this returns; 0 or an errno */
int	 lx_os_rproc_boot(void);
/* the radio's own address (six bytes), if the machine has one for it: 1, or 0 and nothing written */
int	 lx_os_radio_address(unsigned char *address);
/*
 * The network the radio is to join, if the machine was given one: its name and its passphrase,
 * into buffers whose sizes come in and whose contents' lengths go out. 1, or 0.
 */
int	 lx_os_network(unsigned char *name, unsigned *name_length, unsigned char *passphrase, unsigned *passphrase_length);

/* ---- frames: the radio as what carries the machine's network interface ---- */
void	 lx_os_net_attach(const unsigned char *address);	/* there is a radio, and this is its address */
void	 lx_os_net_link(int up);				/* frames can pass now (a network is joined) / no longer */
/* an Ethernet frame has arrived; checked: the radio found its IPv4 header and TCP/UDP checksums good */
void	 lx_os_net_input(const unsigned char *frame, unsigned long length, int checked);
/*
 * lx_transmit()'s flags: the frame's 802.11 traffic identifier (0-7, its WMM class) and whether the radio is
 * to fill in its IPv4 header and TCP/UDP checksums (the stack left them, with the pseudo-header's sum in place).
 */
#define LX_TX_TID(flags)	((flags) & 7u)
#define LX_TX_CSUM		0x100u

/*
 * ---- the radio's interrupts (wifi_irq=1). The radio raises one by writing a number to an address
 * (an "MSI": the GIC's register that raises the SPI of that number); vector v of its 32 is data + v.
 * The driver's work for one is done in thread context, on the kernel's thread for them: the
 * function given for a vector is called there after it has fired, with the vector masked until
 * lx_os_irq_enable(). Nothing of the driver runs in an interrupt.
 */
int	 lx_os_irq_msi(unsigned long long *address, unsigned *data);	/* where and what: 1, or 0 (no interrupts) */
int	 lx_os_irq_attach(unsigned vector, void (*function)(void *), void *argument);	/* masked to begin with; 0 or an errno */
void	 lx_os_irq_enable(unsigned vector);
void	 lx_os_irq_disable(unsigned vector);			/* returns when its function is not running */
void	 lx_os_irq_detach_all(void);				/* returns when no function is running */
unsigned long long lx_os_irq_count(unsigned vector);		/* how many have arrived */

/*
 * ---- the PCIe radio's MSIs as LPIs of the GIC's ITS (radio model 1; wifi_its=0: lx_pci.c's RAM mailbox and 1 ms poll).
 * lx_os_pci_msi(): where the radio writes (an IOVA of its SMMU context, the ITS's doorbell) and what: vector v is data + v.
 * 0, -1 with wifi_its=0, or a (Darwin) errno: then the mailbox. lx_os_pci_msi_wait(): sleeps until a vector fires or the time is up; the vectors that
 * fired since the last call (a bit each), 0 after the time. Nothing of the driver runs in an interrupt.
 */
int	 lx_os_pci_msi(unsigned vectors, unsigned long long *address, unsigned *data);
unsigned lx_os_pci_msi_wait(unsigned milliseconds);
void	 lx_os_pci_msi_off(void);					/* no more; returns when no interrupt of it is being taken */
unsigned long long lx_os_pci_msi_count(unsigned vector);	/* how many have arrived */

/* ---- the station: scanning and joining, for whoever asks the kernel (board/sta.h) ---- */
void	 lx_os_station(const struct hakios_sta_ops *ops);	/* here it is, to be asked; NULL: no longer (returns when no call is under way) */
void	 lx_os_station_lost(int error);				/* the network joined is gone by itself */
void	 lx_os_station_restart(void);				/* the radio's firmware is gone: the radio off and on again */

/*
 * ---- the names the object shows the kernel. lx_start(): bring the driver up on the radio and
 * do what the kernel's options ask (scan; join a network). 0, or an errno. Returns when that is
 * over or has failed; with a network joined the driver stays up, lx_transmit() sends an
 * Ethernet frame through it (0, or an errno; called by one thread, the kernel's own for that),
 * and lx_stop() leaves the network and takes the driver down in order (and does nothing if it
 * is not up).
 */
int	 lx_start(void);
int lx_os_pcie_down_status(void);
void lx_os_runtime_state(int phase, int error);
void lx_os_qrtr_diagnostic(void);
int lx_os_pcie_pm_start(void);
void lx_os_pcie_pm_sample(void);
/* doze (lx_80211.c): C2's link sleep/wake, WAKE# (cb in interrupt context), the words, a counts line, en0's IPv4 */
int lx_os_pcie_sleep(_Bool fast_mhi);
int lx_os_pcie_wake(void);
int lx_os_pcie_wake_irq(void (*cb)(void));
void lx_os_pcie_wake_arm(int on);
int lx_os_pcie_wake_line(void);
unsigned lx_os_pcie_sleep_mode(void);
void lx_os_doze_config(unsigned *on, unsigned *idle_ms, unsigned *ps);
bool lx_os_rx_filter_asked(unsigned *mode);
void lx_os_doze_stats(const char *text);
unsigned lx_os_doze_patterns(void);
void	 lx_os_rx_ours(void);	/* a frame for us reached the host: the system stays awake a moment (Android's rx wake lock) */
void lx_os_doze_event(const void *event);
unsigned lx_os_doze_kick_mode(void);
int lx_os_wifi_ipv4(unsigned *be_addr);
void	 lx_stop(void);
int	 lx_transmit(const unsigned char *frame, unsigned long length, unsigned flags);
/*
 * The system about to sleep: the radio dozes now (frames sent meanwhile wait), waiting up to ms for it; 2 dozing, 0 or 1
 * not, -1 no doze thread, -2 no driver. lx_doze_sleep_over() at the wake: what waited goes.
 */
int	 lx_doze_for_sleep(unsigned ms);
void	 lx_doze_slept(unsigned long long ns);	/* the system slept ns, the radio dozing (a doze's length) */
unsigned lx_rx_ours_ms(void);			/* ms since the last frame for us reached the host; ~0u none */
void	 lx_doze_sleep_over(void);
/* before lx_start(), if the kernel wants it early: take the memory the radio will be shown. 0, or an errno. */
int	 lx_prepare(void);

#endif
