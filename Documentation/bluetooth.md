# Bluetooth

Bluetooth for Darwin on a Qualcomm phone whose controller is on a UART of the SoC (a WCN6750 and its kind, and the QCA6490 of the OnePlus 10 Pro): the
controller powered, identified and given its firmware by the kernel, then handed to Darwin's own bluetoothd, which takes
it for one of Apple's. Kernel: `drivers/board/bt_uart.c` (the controller), `bt_host.c` (what bluetoothd opens),
`bt_hci.h`, `bt_qca.h`, `bt_queue.h` (the parts that are plain data), `drivers/iokit/BoardBluetooth.cpp` (the service).
On redwood the WCN6750 runs through its own driver, `bt_wcn6750.c` (below), with this `bt_host.c`: there it pairs keyboards and game controllers.
On the OnePlus 10 Pro the QCA6490 runs through `bt_qca6490.c` and the shared `radio.c` (below), and `bt_host.c` adds
client-follow power, crash recovery, access control and the runtime control nodes.

## How it fits together

```
bluetoothd (Darwin 27, as 16.7)
   │  IOServiceNameMatching("bluetooth")       → BoardBluetooth: local-mac-address, transport-encoding 3 (H4BC)
   │  PF_SYSTEM com.apple.uart.sk.bluetooth     → bt_host.c's kernel control: the channel's UUID (getsockopt
   │                                               0x40105412), the UART's termios kept and given back
   │  os_channel_create(UUID)                   → a Skywalk kernel pipe: whole H4 packets, one a slot
   │  write /dev/btwake, /dev/btreset, /dev/btpoweroff (power-on/wake, reset, power-off through bt_host.c)
   ▼
bt_host.c: a thread carrying packets
   │  what bluetoothd wrote (a line of bytes) → whole packets → answered here (bt_hci.h), or to the controller
   │  what the controller says → changed as bluetoothd is to see it (bt_hci.h) → a ring of whole packets → the channel
   ▼
bt_uart.c: the controller on the QUP GENI UART, 115200 baud, CTS/RTS
   power (RPMh votes, the PMIC's BT_EN), clocks, pins → HCI_Reset → EDL_PATCH_GETVER →
   the patch and the configuration (bt_qca.h) → HCI_Reset → board_bt_start()
```

What the bridge does when the two sides go at different speeds, or bluetoothd comes and goes:

- **A full line.** What bluetoothd writes waits in a line of 64 KB until the controller takes it (the QCA6490 link runs at
  3.0 Mbit/s, about 300 KB/s raw; the generic UART starts at 115200). A packet the line has no room for stays in its slot of the channel, with those after it, in their order,
  and the channel is told once the line has drained; a write to the kernel control goes in whole or is refused
  (ENOBUFS). Nothing of a command or an ACL packet is thrown away for want of room.
- **Turns.** The thread takes eight packets from the controller at most, then what bluetoothd wrote: a scan's reports
  coming back to back do not keep a command waiting.
- **Sessions.** What the controller says is queued only while bluetoothd has the channel. A channel opened, or the
  kernel control connected, starts with nothing of the last session's.
- **A start that fails** takes away what it made: the nodes, the pipe, the kernel control, and the service, which is
  made last. The controller's driver powers the controller down then.

## The levels

| Boot argument | What happens |
| --- | --- |
| `bt=-1` | Read and said, nothing written: the serial engine, its pins, the PMIC's enable GPIO, the supplies in the command database (`phone_look` asks for it). |
| `bt=1` | Power, clocks, pins, the UART in four configurations in turn until HCI_Reset is answered, the version read; then powered down at the run's end. |
| `bt=2` | All of `bt=1`, the firmware the board names sent, HCI_Reset, and the controller handed to Darwin (`phone_bt`). |
| `bt_fw=0` | With `bt=2`: no firmware, the controller as its ROM runs. |
| `bt_quirks=BITS` | What is answered or changed between bluetoothd and the controller (below); default all of them. |

## What the board says

`bluetooth { }` of `board.dts` (`arch/arm64/boot/dts/_template/board.dts` explains each key): the serial engine and its
wrapper, the clocks and their votes, the UART's pins and function, the PMIC's enable GPIO, the controller's ready pin,
the supplies and the RF clock by their command database names -- and its firmware:

```
bluetooth {
	...
	firmware = "fw";                // the small image's directory (default fw)
	rampatch = "msbtfw11.mbn";      // the patch to the controller's ROM: a TLV file (.tlv) or an ELF one (.mbn)
	nvm = "msnv11.bin";             // its configuration, sent after the patch
};
```

The files are the phone's own, from its Android (`adb pull /vendor/bt_firmware/image/ userland/fw-bt/` at the top of
the checkout; `userland/userland/build.sh` puts them into `fw/`). `tools/boards.py status NAME` says which a phone sends.

## The firmware

As Linux's Qualcomm driver sends it (`board/bt_qca.h`, written from what that driver does): each file in segments of at
most 243 bytes, each the vendor command 0xfc00 with the TLV request 0x1e; the controller answers a segment with a vendor
event or a Command Complete, status 0 -- unless a TLV patch's download mode says it leaves that answer out, and the last
segment is answered whatever the mode. The configuration is sent as it is: Linux turns on the controller's in-band sleep
and a faster UART in it, which this driver, at 115200 baud and without that sleep protocol, does not want. Then
HCI_Reset, and the controller runs what it was given.

## What is answered or changed (`bt_quirks=`)

bluetoothd was written for Broadcom's and Apple's controllers. What a Qualcomm one does not answer as it wants is
answered in the kernel, each a bit of `bt_quirks` (`board/bt_hci.h`, after HakiOS's MediaTek port and the OnePlus Nord 2
port of iOS built on it, APSL 2.0):

| Bit | What |
| --- | --- |
| `0x01` | Broadcom's and Apple's vendor commands (OGF 0x3f) answered done, with what bluetoothd's parsers read after the status; never sent to the controller. |
| `0x02` | Read/Write Default Erroneous Data Reporting answered (bluetoothd's initialisation ends with it). |
| `0x04` | Read Local Supported Commands: the LE commands bluetoothd counts on, and the reporting above, said. |
| `0x08` | The controller's own vendor events not handed on: bluetoothd would take them for Broadcom's. |
| `0x10` | LE Read Periodic Advertiser List Size answered: after the one extended-advertising command of the initialisation, a controller may refuse legacy LE scanning. |
| `0x20` | The controller's debug ACL stream (handle `0x2edc`) not handed on. |
| `0x40` | Broadcom's multi-core LE scan commands (`0xfe37`/`0xfe29`) carried out as HCI extended scan (`0x2041`/`0x2042`) and their answers rewritten. |
| `0x80` | Random addresses asked for an advertising set (`0x2035`) before the set exists kept and replayed when it is made (`0x2036`). |
| `0x100` | Legacy LE commands translated to the extended LE set once extended commands are active; extended advertising reports split back to legacy reports (`bt_le_*` in `board/bt_hci.h`). |

## What the log says

`tools/logcheck.py` (and the end of `./bench run`) has three rows for it: the controller (`bt-uart:`), the service
(`bt: service "bluetooth" registered`) and Darwin (`bt: com.apple.uart.sk.bluetooth connected by bluetoothd`,
`bt: the channel opened`). In order, a run that goes all the way says:

```
bt-uart: product id ..., patch version ..., ROM version ..., SoC id ...
bt-uart: sending /fw/msbtfw11.mbn: an ELF patch, N bytes in M segments (...)
bt-uart: /fw/msbtfw11.mbn taken
bt-uart: /fw/msnv11.bin taken
bt-uart: identification complete; the firmware taken
bt: service "bluetooth" registered (address ..., transport H4BC)
bt: ... is Darwin's: service "bluetooth", /dev/btwake, the Skywalk pipe and com.apple.uart.sk.bluetooth made
bt-uart: the controller is Darwin's from here on
bt: com.apple.uart.sk.bluetooth connected by bluetoothd (pid N, unit N)
bt: the channel opened by pid N
```

What each failure means: [troubleshooting.md](troubleshooting.md), "Bluetooth". The steps on a phone, smallest first:
[phone-test.ru.md](phone-test.ru.md).

## Tests

| Test | What it holds |
| --- | --- |
| `workbench/bt_uart_test.c` | The driver against models of the serial engine, the clocks, RPMh, the pins, the PMIC's arbiter and a controller: what it reads before it writes (and nothing of the engine while its clocks are off), every refusal, the four UART configurations, the version, the firmware sent whole and answered as its mode says, each way it can fail, packets longer than the FIFO, the line brought back in step, a packet that does not go out whole and nothing sent after it. |
| `workbench/bt_hci_test.c` | Packets' lengths; what is answered here and what goes to the controller; the controller's events as bluetoothd is to see them. |
| `workbench/bt_qca_test.c` | The firmware's files told apart, every byte in segments, which answers each mode leaves out, what an answer says. |
| `workbench/bt_queue_test.c` | The line and the ring, held to a plain list over twenty thousand steps. |
| `workbench/bt_host_test.c` | The kernel control, one socket at a time: a second refused while one is connected, and the first one's half-written packet reaching the controller whole; what comes from a socket that is not the connected one refused. |
| `workbench/bt_qca6490_test.c` | The QCA6490 helpers: version/board-id/build-label parsing, GF/default NVM naming, NVM tags 2/17/27/161 made fit, TLV modes and QCA baud codes. |

`bt_host.c` itself -- Skywalk, the kernel control, the nodes -- is the kernel's glue around those, and is compiled by the
kernel's build only (`kernel/syntax-check.skip`); its kernel control is run on the host as well, with a Skywalk that
never opens a channel (`bt_host_test.c`).

## Not yet

- Seen on a phone.
- **On the generic `bt_uart.c` path** there is no faster UART and no in-band sleep; audio would want more. The runtime
  power/wake/reset callbacks and crash recovery are used only where a controller driver supplies them (`bt_qca6490.c`
  does; `bt_wcn6750.c` and `bt_uart.c` do not). The nodes `/dev/btwake`, `/dev/btreset` and `/dev/btpoweroff` are
  meaningful with those callbacks, and the kernel control and nodes are now owned by `bluetoothd`'s runtime user
  (uid/gid 501, mode 0600 for the nodes; the kernel control accepts root or `bluetoothd`/`BlueTool`/`hcitest`).

## The QCA6490 on the OnePlus 10 Pro (`bt_qca6490.c`, `radio.c`)

On a Darwin 27 RAM boot with the matching `bluetoothd`, launchd job and Bluetooth audio plug-in
supplied by the ramdisk, the tester paired earphones and played music through them. Initial discovery
felt slow. The separate four-second `blue_test scan` checks BLE only and does not time Classic inquiry.

The OnePlus 10 Pro has a QCA6490 combo radio: Wi-Fi on PCIe0 and Bluetooth on QUP2 SE5 (`0x00894000`, wrapper
`0x008c0000`, GIC INTID 619). The board's `bluetooth { }` node gives the engine, wrapper, pins 76-79 (`qup20`, 2 mA;
CTS none, RTS pull-down, TX pull-up, RX none), `BT_EN` pin 81, `SW_CTRL` pin 82, `XO_CLK` pin 204, the GCC vote/RCG
offsets, the RPMh BCM name `QUP2`, the PDC wake route (GPIO79 -> PDC pin 74 -> GIC INTID 586), and the firmware
directory/names (`fw`, `hpbtfw21.tlv`, `hpnv21`). The feature is `bluetooth-qca6490` and the driver is **on by default**
when that feature and `CONFIG_BT_QCA6490` are present; `bt=0` leaves it off and `bt=-1` only looks.

### Darwin 27 image checks

Put the phone's `hpbtfw21.tlv` and `hpnv21*` in `firmware/negroni/fw/` before building the small image.
For an existing extraction, check that `rootfs/usr/sbin/bluetoothd` and
`rootfs/System/Library/Audio/Plug-Ins/HAL/BTAudioHALPlugin.driver/` are present. Extract missing files
from the same IPSW. On 24B119 the daemon exceeds the usual 10 MiB program limit. Without its executable,
`mkjobs.py --rest` skips the job even when the source plist is present.

Build the jobs before rebuilding the system image. Verify that `jobs26/com.apple.bluetoothd.plist`
provides `com.apple.bluetooth.xpc` and that the launchd cache includes this job. A RAM boot that reuses
an older system volume also reuses its launchd cache. If the controller passes HCI reset but powers
down after three seconds without a client and `blue_test scan 10` reports “Bluetooth not supported”,
check for the daemon and job before debugging the UART.

### Shared radio power

`board/radio.c` (API in `include/board/radio.h`) owns the QCA6490's power rails and enable pins for both Wi-Fi and
Bluetooth. The six RPMh rails (smpe2, smpb11, smpb10, smpc1, smpb12, ldoe7) are resolved once and voted **on only**:
no rail is ever voted off, including on failure, normal down or the panic/loader-return path (smpb12 is shared with
UFS). The four shared BT rails are smpb11/smpc1/smpb12/ldoe7 at 966/1900/1350/2800 mV. Normal transitions are serialized
by a sleepable mutex, RSC transactions use the bounded shared lock and are never held across XO/power delays, and an
uncertain transaction stays quarantined. WLAN bring-up never drops `BT_EN` when Bluetooth owns it or the pin is high;
with BT low it keeps the cold WLAN sequence and the 100 ms spacing. BT bring-up lowers only `BT_EN`, waits 50 ms plus
500 ms when WLAN is low (temperature unknown), pulses XO for 200 us, raises `BT_EN`, holds XO 6 ms, waits 50 ms and
checks `SW_CTRL`. Normal down lowers only the requested enable (BT waits 100 ms). `hakios_pcie.c` keeps PERST/CLKREQ
and its own clock/PHY journal and calls this module for WLAN power. `hakios_radio_panic_quiesce()` is a terminal,
lock-free path that only clears the enable output bits from cached mappings and blocks later normal ups.

### UART, firmware and identity

Before touching SE5 the driver casts the RPMh BCM `QUP2` vote (5000 kB/s, the SM8450 QUP core/2x need), sets the GCC
APCS vote bits (core, s_ahb, m_ahb, core_2x, s5), treats hardware-gated AHB branches as running, and selects the S5 RCG
DFS level/table entry for the baud rate (16 samples a bit). The controller starts at 115200 baud, 8N1, RTS/CTS FIFO
mode, with the RX FIFO drained after power-up. The boot sequence sends HCI_Reset, `EDL_PATCH_GETVER` (`0xfc00`/`0x19`),
switches to **3.0 Mbaud** with `0xfc48` code `0x0e` (3.2 Mbaud has no SM8450 clock level), streams the TLV rampatch in
243-byte segments honoring its download mode (mode 3 acknowledges only the final segment), reads the board ID
(`0xfc00`/`0x23`), selects `hpnv21[g].bXX` or `hpnv21[g].bin`, patches the NVM (tag 17 baud/IBS, tag 27 deep sleep,
tag 2 address, tag 161 Wi-Fi coexistence bit), downloads it, turns controller logging off (`0xfc17`), resets, reads the
build label, writes the address with `0xfc14` and verifies it with `HCI_Read_BD_ADDR` `0x1009`. The identity and
firmware logs never print address bytes, only the source and the comparison result (the opt-in `bt_trace` packet-head
log can still show packet bytes, so avoid it in shared logs).

The firmware is packaged from the phone's `bluetooth` partition into `userland/fw-bt/` (the vendor files are not in
the repository) and `userland/userland/build.sh` copies them to the small image's `fw/`. The Bluetooth address comes
from one provisioned value: the loader accepts `btmac=<12 hex>` and uses it for `/chosen mac-address-bluetooth0`
(never printing it), the registry `local-mac-address` reads the same property, and the driver uses those same six
bytes for the NVM and `0xfc14`; a missing or invalid address fails bring-up instead of falling back to the NVM
placeholder. The loader's `/product` node supplies `bluetooth` and `bluetooth-le` = true for MobileGestalt. Apple's
`bluetoothd`/`BlueTool` keep their original signatures/entitlements; `/private/var` on the flash (`var_apfs=1`) keeps
Keychains and SCPreferences (including the Bluetooth switch and device name) across boots.

### Interrupts, wake, IBS and runtime control

SE5's GIC SPI 619 is attached and unmasked only while the driver waits; RX and TX completion are interrupt-driven after
bring-up. The `board_bt_controller` callbacks drive the whole H4 path for `bt_host.c`. Qualcomm in-band sleep bytes
(`0xfe` SLEEP_IND, `0xfd` WAKE_IND, `0xfc` WAKE_ACK) are consumed only at packet boundaries: the host answers controller
wakes, sends SLEEP_IND after 2000 ms of TX idle, and clears only the GCC APCS vote bits it added once both directions
are asleep. A host TX while asleep ungates clocks and sends WAKE_IND (up to 3 x 100 ms waits for WAKE_ACK). Controller
wake while gated uses GPIO79 as a falling-edge wake through the PDC (pin 74 -> GIC 586; `pins { pdc-spi-cfg }` tells the
PDC it is an edge) and the drive restores the `qup20` mux on wake; if the PDC route cannot be set up the driver never
gates the clocks. The weak `hakios_bt_qca6490_soc_suspend()` / `_soc_resume()` hooks in the system sleep path put the RX
pin in the wake state before sleep and restore it after.

**RTS stays "ready" while the clocks are off.** With its clocks gated the UART lets RTS fall to "not ready", and the
controller then never sends its wake byte: it stays awake with what it has to say (`SW_CTRL` high all the time, the
radio's clock and supplies on) until the host's next command. `SE_UART_MANUAL_RFR` holds the line before the read is
stopped, and gives it back to the hardware once the read runs again. Not the wake's kind (level or edge) was why the
controller went unheard, as the commit message of `95058220` has it: its line never fell.

**Quiet in a sleep.** `bluetoothd` scans 30 ms every 3 s with the screen off and leaves it to the controller to drop the
adverts nobody asked for. This one passes them all on, and each would wake the phone. `board_bt_quiet()` takes the
advertising-report bits out of the LE event mask just before a system sleep and puts them back after it; connections,
paired devices and everything else still wake it. `kern.hakios.bt_quiets` counts the times, `kern.hakios.bt_ibs` shows
the serial link's sleep as it is.

`bt_host.c` follows the client: `/dev/btwake`, `/dev/btreset` and `/dev/btpoweroff` request power-on/wake, a full
reset/reload and power-off through a power worker; losing the last kernel-control/Skywalk client powers the BT half
down after `bt_off_ms` (default 3000 ms) without touching Wi-Fi, and a later client brings it back with the full
firmware reload and the same address. A failed controller answers HCI commands locally with status 0x03
(Hardware Failure) rather than hanging bluetoothd (`bt_dead=0` gives EIO, `bt_dead=2` refuses new clients). A hardware
error event (`0x10`) or the Qualcomm `0x0108` dump vendor event is inspected before vendor-event filtering; a bounded
worker (at most 4 resets per boot, 5 s cooldown) cycles BT and reloads the firmware, leaving Wi-Fi alone. The BlueTool
stand-in writes `/dev/btwake` and waits on `kern.hakios.bt_state` so later `boot`/`init` requests re-bring-up rather than
assuming the first boot.

### Audio and access

The system image now includes `BTAudioHALPlugin.driver` alongside `HakiosAudio.driver`, and `bluetoothd`'s XPC service
is allowed to start (it is a Mach service of bluetoothd's job); A2DP/AVRCP ACL traffic is carried by the enlarged
64 KiB TX/RX queues and 4096-byte Skywalk slots (96 TX / 192 RX slots, 128 KiB/256 KiB kernel-control buffers). SCO/H4
type 3 framing passes through end to end, but whether this firmware routes voice over HCI or only through the Android
BTFM/SLIMbus path is not established; the latter would need an ADSP PCM route. The kernel control accepts root or
`bluetoothd`/`BlueTool`/`hcitest`; `/dev/btwake`, `/dev/btreset` and `/dev/btpoweroff` are owned by uid/gid 501 mode
0600. Runtime pairing, keychain use, persistence across reboot and call audio still need an on-phone test.

## The WCN6750 as redwood has it (`bt_wcn6750.c`)

redwood's Bluetooth is the WCN6750's: a controller of its own on a UART of the SoC (the Wi-Fi half of the same chip
runs on the SoC's Wi-Fi DSP, `board/wifi.c`). The kernel powers it, gives it the phone's own firmware and hands it to
Darwin's own `bluetoothd`, which takes it for the Broadcom chip of the iPhone 11 this phone says it is. Boot argument
`bt=2`, board feature `bluetooth-wcn6750`.

### How it fits together

```
Settings, apps ──CoreBluetooth/XPC── bluetoothd (Darwin 27, MobileBluetooth-2701.7.1)
   │  IOServiceNameMatching("bluetooth")     → BoardBluetooth.cpp: local-mac-address (/chosen mac-address-bluetooth0),
   │                                            transport-encoding 3 ("H4BC")
   │  com.apple.BlueTool {"boot", "init"}     → inject_bluetool.c in BlueTool's process: answered by
   │                                            kern.hakios.bt_state (2: the kernel has booted the controller)
   │  PF_SYSTEM com.apple.uart.sk.bluetooth  → board/bt_host.c: the Skywalk channel's UUID, the UART's termios
   │  os_channel_create(UUID)                 → a Skywalk kernel pipe, one whole H4 packet a slot
   ▼
board/bt_host.c: one thread, asleep until the UART's interrupt or bluetoothd's write
   │  bluetoothd's commands → to the controller, or answered here (board/bt_hci.h: Broadcom's vendor commands)
   │  the controller's packets → bluetoothd (its own log, ACL handle 0x2edc, and vendor events left out)
   ▼
board/bt_wcn6750.c: the WCN6750 on serial engine 7 of the first QUP (0x99c000), pins 28-31, SPI 608
   supplies by RPMh → clocks → UART (own loopback) → BT_EN (pin 85) low/high → EDL_PATCH_GETVER →
   0xfc48, the UART at 3.2 Mbit/s → patch configuration → msbtfw11.mbn → msnv11.bin (made fit)
   → logging off → HCI_Reset → hakios_bt_start()
```

`bluetoothd` decides its chip by the device type (`MGIsDeviceOfType`: an iPhone 11's Broadcom) and scans the way that
chip does, through Broadcom's multi-core scan commands `0xfe37`/`0xfe29`. The bridge carries them out as HCI's own
extended scan, `0x2041`/`0x2042`, and gives the controller's answers back under the vendor opcodes (`bt_translate`,
`bt_untranslate`); the controller's LE Extended Advertising Reports go to `bluetoothd` as they are. (Its debug settings
`EnableScanCore`/`LowPowerCoreScan`, which iOS 16.5's `bluetoothd` heeded, change nothing in Darwin 27's, managed or not.)

### The device's name

As on an iPhone: Settings > General > About > Name calls `SetDeviceName()` (Preferences.framework), which asks
lockdownd (`lockdown_set_value`, `DeviceName`); lockdownd writes the system configuration's ComputerName, HostName and
LocalHostName; configd's PreferencesMonitor puts them in its store (`Setup:/System`); `bluetoothd`, which watches that
key, writes the radio's name again (`Write_Local_Name`, `0x0c13`, and the inquiry answer, `0x0c52`), and Settings'
Bluetooth pane says "discoverable as" it. The name is kept in `/var/preferences/SystemConfiguration/preferences.plist`
between boots.

- lockdownd has no Mach service, only its sockets, so `mkjobs.py --rest` never takes it: it is named in
  `root26-ios.sh`'s JOBS. Jobs live in the system image on the flash (`LAUNCHDAEMONS=$IOS/jobs26 mkimage26.py`), so
  a new one takes the image written again. Without lockdownd, About's Name changed nothing.
- configd shows the name only to a process with `com.apple.developer.device-information.user-assigned-device-name`
  (`bluetoothd`, lockdownd and Settings have it; iOS 16's device-name privacy): to anyone else `Setup:/System` is
  there with no value, and so is MobileGestalt's `UserAssignedDeviceName`. `net_test`, which names an unnamed device
  "iPhone", reads the preferences instead (it used to read the store, took every device for unnamed and wrote
  "iPhone" over the user's name at each boot).
- `devname_test [NAME]` (in `/redwood/bin`): sets the name as About does and reads it back from MobileGestalt,
  configd and the preferences, with both entitlements.

### Boot arguments

| Argument | |
| --- | --- |
| `bt=-1` | Reads and says: the pins, the clocks and their preset rates, the supplies in the command database. Nothing written. |
| `bt=1` | Powers the controller and reads its version; powered down at the run's end. |
| `bt=2` | All of it, and the controller handed to `bluetoothd`. |
| `bt_fw=0` | With `bt=2`: no firmware, the controller as its ROM runs. |
| `bt_baud=115200` | The UART left at the ROM's speed; by default it goes to 3.2 Mbit/s after the version (Linux's speed: the patch in 0.8 s, not 15). |
| `bt_nvm=N` | 1 (default) the NVM made fit; 2 the same with its deep sleep left; 0 no NVM. `bt_nvm_file=NAME`: another file of `fw/` in its place. For bisecting the NVM. |
| `bt_quirks=BITS` | What is answered or changed between `bluetoothd` and the controller (`board/bt_hci.h`). |
| `bt_trace=N` | The first N packets each way in the log: `>` to the controller, `<` from it, `=` answered here. |

`sysctl kern.hakios.bt_state`: 0 none, 1 coming up, 2 `bluetoothd`'s, 3 identified only, -1 failed.

### The firmware

The phone's own, from its Android: `adb shell cat /vendor/bt_firmware/image/msbtfw11.mbn` and `msnv11.bin` into
`firmware/redwood/fw/` (never published). The two digits are the ROM version's (`btqca.c`); the driver asks for the
ones the controller names.

As Linux's `btqca.c` sends them to a WCN6750: the patch configuration (`0xfc00`/`0x28`) first; the patch, an ELF file,
in segments of 243 bytes of which only the last is answered; 10 ms; the NVM, every segment answered; the controller's
own logging off (`0xfc17`); `HCI_Reset`. The NVM is changed as Linux changes it, for this host
(`bt_qca_nvm_fit`): tag 17's UART speed the host's (the phone's file says 3.2 Mbit/s), in-band sleep off; tag 27's deep
sleep off; tag 2 the address Darwin is given; and tag 161's first word without bit 17, as linux-firmware's
`msnv11.bin` for the same chip (the sc7280 boards, whose Wi-Fi is ath11k's as here) has it. With that bit, the
Wi-Fi of the same chip stopped hearing 5 GHz the moment it began to join while the patch ran, and never joined; found by
halves (`bt_nvm=0` joined; tags 153, 154, 161 as linux-firmware's joined; 161 alone; the bit alone).

### What the phone showed (and xnu-kernel-qcom's `bt_uart.c`, which this comes from, had not run into)

| Seen | What it was | Done |
| --- | --- | --- |
| no answer to the version, a `0x00` first | a break and a stray byte while the controller powers up | RX emptied after BT_EN; bytes before an event passed over |
| the version read wrong (ROM `0x124`) | a WCN3991-or-later's answer has one byte more before the version | `bt_qca_version_answer`: `edl->data + 1` |
| the wrapper's S AHB clock "off" | it is in hardware-controlled gating (`0x8000000a`) | a branch in HW_CTL counts as running |
| the first command after a restart of RX lost | a read started over one still being cancelled (`S_CMD_OVERRUN`) | the cancel waited for, aborted if need be |
| a stream of `0x02 ...` after the patch | the controller's log, ACL on handle `0x2edc` | whole packets read; the log left out, here and for `bluetoothd` |
| `0xfe` from the controller | Qualcomm's in-band sleep, which the patch speaks whatever the NVM says | its WAKE_IND answered with WAKE_ACK |
| Settings white once reopened | `bluetoothd` left at once (no controller), then waited for BlueTool, which waited for MobileGestalt's Wi-Fi vendor | the driver; BlueTool answered by the kernel's state |
| the Wi-Fi never joins once Bluetooth runs first | tag 161 bit 17 of the phone's NVM, which Android's Wi-Fi driver copes with and ath11k does not | cleared (above) |
| Settings finds nothing, no advertising reports | `bluetoothd` scans with Broadcom's multi-core commands, answered and never run | carried out as HCI's extended scan |
| `bluetoothd` aborts, `ByteStream_NumReadBytesAvail(*pBs) >= 4` | a vendor command answered with a status alone where its parser reads more | the lengths of every Broadcom vendor command's answer, read off `bluetoothd`'s code (below) |

### Vendor commands

`bluetoothd` sends a Broadcom chip ~150 vendor commands at its start and more when it scans. Each goes through
`OI_HCI_VendorCmd` (`bluetoothd+0x61e0c`) with its OCF, its parameters and the parser of its answer. The table in
`board/bt_hci.h` was made by reading every such call (OCF, first parameter byte, parser) and what each parser reads:
a status-only parser nothing more, `_BCM_ByteStreamEventParser` more than one byte (with one or none the command is
dropped and `bluetoothd` leaves, "VSC stall detected"), the others the sum of their `ByteStream_NumReadBytesAvail`
assertions.

### Not yet

- A device found in Settings and paired: the radio scans (LE extended reports from the devices around, an inquiry
  answered by none in pairing mode), but none nearby was pairable to see it to the end.
- Advertising: `bluetoothd` gives advertising sets random addresses (`0x2035`) before it makes them (`0x2036`), which
  the controller refuses as it should (`0x42`).
- (Not Bluetooth's: after the Wi-Fi is switched off and on in Control Center, `wifid`'s scans come back empty although
  the kernel's find the access points -- with `bt` off too.)
- The host's own in-band sleep (the controller is never told the host sleeps), and the controller powered down
  when Bluetooth is switched off.
- Who may talk to the controller: the kernel control is not privileged and the nodes are 0666 (`bluetoothd` runs as
  `mobile`).

### Tests

`workbench/bt_wcn6750_test.c`: the version and segment answers as the phone sent them, the ELF patch's answers, the NVM made fit,
the vendor answers' lengths, the controller's log left out, the two queues.
