/*
 * SM8450 shared WLAN/BT power for the QCA6490, implemented by board/radio.c.
 * No hardware access or boot-time enable is introduced by this header.
 */
#ifndef _SYS_HAKIOS_RADIO_H_
#define _SYS_HAKIOS_RADIO_H_

#ifdef __cplusplus
extern "C" {
#endif

#define HAKIOS_RADIO_WLAN  (1u << 0)
#define HAKIOS_RADIO_BT    (1u << 1)
#define HAKIOS_RADIO_ALL   (HAKIOS_RADIO_WLAN | HAKIOS_RADIO_BT)

/*
 * Thread context, may sleep; 0 or a positive errno. A zero or unknown mask
 * returns EINVAL before any hardware access. Transitions, including the
 * shared XO pulse, are serialized; repeated requests are idempotent. A
 * combined up runs WLAN first and then BT. A failed up leaves that half
 * disabled, preserves any pre-existing owner and does not report a half it
 * did not acquire as owned. No rail is ever voted off, including on failure,
 * down or the panic path. RSC transactions use the bounded shared lock and
 * that lock is never held across power waits.
 *
 * WLAN up never writes BT_EN when BT is owned or its pin is already high.
 * With BT low it retains the cold WLAN sequence (WLAN_EN low, optional
 * unowned BT_EN low, prepare, rails, 100 ms, XO low/10 ms, XO high/200 us,
 * WLAN_EN high/6 ms, XO low/50 ms). With BT already up it skips the BT
 * discharge wait but still pulses XO around WLAN_EN. BT up drives only
 * BT_EN low (50 ms, plus 500 ms when WLAN is low because temperature is
 * unknown), pulses XO, raises BT_EN, holds XO 6 ms, waits 50 ms and checks
 * SW_CTRL; it never drives WLAN_EN. Normal down deasserts only the requested
 * enable(s); BT down waits 100 ms after lowering. There is no implicit
 * reference counting: each half has one logical owner.
 */
int hakios_radio_up(unsigned mask);
int hakios_radio_down(unsigned mask);

/*
 * WLAN up with a callback called under the transition lock after WLAN_EN is
 * low and before the rail votes. PCIe uses it to configure and journal CLKREQ
 * in the cold write order. The callback must not call a radio API. An
 * already-owned WLAN request skips the callback.
 */
int hakios_radio_wlan_up(int (*prepare)(void));

/*
 * 0: none/complete; EBUSY: still owned; EIO: uncertain/quarantined. After the
 * terminal panic quiesce this reports 0: both enables were forced low and all
 * normal operations are refused.
 */
int hakios_radio_down_status(unsigned mask);

/*
 * Terminal panic/reboot handoff for all halves: cached MMIO mappings only,
 * clears the enable output bits, no locks, waits, allocation, XO writes or
 * rail votes. The caller must have disabled local interrupts and confirmed
 * that every other CPU abandoned normal work before calling this. Every
 * normal up afterwards returns ESHUTDOWN; a normal down refuses with
 * ESHUTDOWN instead of reasserting anything. PCIe still owns PERST/CLKREQ,
 * its clocks/PHY/register undo and its endpoint shutdown.
 */
void hakios_radio_panic_quiesce(void);

#ifdef __cplusplus
}
#endif
#endif /* _SYS_HAKIOS_RADIO_H_ */
