/*
 * Stand-ins for Apple's closed kernel extensions: just enough of each for the stock Darwin
 * user space to work on a machine without Apple hardware. The platform expert
 * (GenericARMPE) starts them once the registry is up.
 *
 *   MiniIOSurface.cpp              IOSurface: pixel buffers shared between processes
 *   MiniIOMobileFramebuffer.cpp    IOMobileFramebuffer: the display (the boot framebuffer)
 *   MiniAppleKeyStore.cpp          AppleKeyStore: the keybag of a device without a passcode
 *   MiniIONetworkStack.cpp         IONetworkStack: what configd's interface namer waits for
 *   MiniIOReport.cpp               IOReportHub: what libIOReport reads the drivers' reports through
 */
#ifndef _IOKIT_MINIDRIVERS_H
#define _IOKIT_MINIDRIVERS_H

#include <IOKit/IOService.h>

void MiniIOSurfaceStart(IOService * provider);
void MiniIOMobileFramebufferStart(IOService * provider);
void MiniAppleKeyStoreStart(void);
void MiniIONetworkStackStart(void);
/* BoardBacklight.cpp: AppleARMBacklight under the display, for CoreBrightness */
void BoardBacklightStart(IOService * display);
/* arch/arm64/kernel/psci_smp.c: RequestPowerChange: the processors of screen_off_cores off while the display is off */
extern "C" void psci_smp_display(bool on);
/* FairPlayKext.cpp: the iPhone's own FairPlay driver, for adid */
void FairPlayKextStart(void);
/* FairPlayCrypter.c: the "com.apple.unfree" text crypter for App Store encrypted Mach-O text */
extern "C" void hakios_fairplay_crypter_start(void);
void MiniIOHIDResourceStart(void);
void MiniIOReportStart(void);

#endif /* _IOKIT_MINIDRIVERS_H */
