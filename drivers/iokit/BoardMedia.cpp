/*
 * disk0: the storage iOS has, as IOKit names it. On an iPhone the IOStorage family publishes the flash as IOMedia
 * objects, the whole of it as "disk0"; MobileGestalt's DiskUsage (libMobileGestalt, iOS 27.2) takes
 * TotalDiskCapacity from it -- IOServiceGetMatchingService(IOBSDNameMatching("disk0")), its kIOMediaSizeKey ("Size")
 * as a 64-bit number -- and Settings' About shows that as the capacity ("Zero KB" when it is not there: -1).
 *
 * Here iOS's storage is the partition darwin (board/ufs.c, /dev/ufs_darwin): the system volume, the data
 * volume and what the kernel keeps between them all lie in it, so it is iOS's whole disk, and it is published as
 * disk0, with the properties an IOMedia of a whole disk has (no partitions of its own are published).
 *
 * There is no IOStorage family in this kernel: IOMedia is declared here, so that matching by the class
 * (IOServiceMatching("IOMedia")) finds it as well as matching by the BSD name.
 *
 * What is around it on an iPhone is here too, as far as something looks for it: the device it is the media of, and on
 * it the APFS container with the volume of the role "System". Settings' iPhone Storage asks for the capacity that way
 * (spaceattributiond, 27.2: APFSContainerGetBootDevice takes the BSD name two above the AppleAPFSVolume whose "Role" has
 * "System"; the capacity is the "Size" of the first IOMedia below that one's IOBlockStorageDevice). None can be opened.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOBSD.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <sys/errno.h>

/* (declared for C in board/ufs.c, which the IOKit side's include paths do not reach) */
extern "C" int hakios_media_publish(const char *bsd_name, uint64_t bytes, uint32_t block_size, int major, int minor);

class IOMedia : public IOService
{
	OSDeclareDefaultStructors(IOMedia);
};

OSDefineMetaClassAndStructors(IOMedia, IOService);

class IOBlockStorageDevice : public IOService
{
	OSDeclareDefaultStructors(IOBlockStorageDevice);
};

OSDefineMetaClassAndStructors(IOBlockStorageDevice, IOService);

class AppleAPFSContainer : public IOService
{
	OSDeclareDefaultStructors(AppleAPFSContainer);
};

OSDefineMetaClassAndStructors(AppleAPFSContainer, IOService);

class AppleAPFSVolume : public IOService
{
	OSDeclareDefaultStructors(AppleAPFSVolume);
};

OSDefineMetaClassAndStructors(AppleAPFSVolume, IOService);

/* MADE (its properties set, or none) put under PROVIDER and published; the registry holds it then */
static bool
media_attach(IOService * made, IOService * provider)
{
	if (!made->attach(provider)) {
		return false;
	}
	if (!made->start(provider)) {
		made->detach(provider);
		return false;
	}
	made->registerService();
	return true;
}

/* The container on MEDIA, and its system volume */
static void
media_volumes(IOService * media)
{
	AppleAPFSContainer * container = OSTypeAlloc(AppleAPFSContainer);
	AppleAPFSVolume * system = OSTypeAlloc(AppleAPFSVolume);
	const OSObject * role = OSString::withCString("System");
	OSArray * roles = role != NULL ? OSArray::withObjects(&role, 1) : NULL;

	if (container != NULL && system != NULL && roles != NULL && container->init() && system->init()) {
		system->setName("System");
		system->setProperty("Role", roles);
		if (!media_attach(container, media) || !media_attach(system, container)) {
			IOLog("media: no APFS container in the registry\n");
		}
	}
	OSSafeReleaseNULL(roles);
	OSSafeReleaseNULL(role);
	OSSafeReleaseNULL(system);
	OSSafeReleaseNULL(container);
}

int
hakios_media_publish(const char *bsd_name, uint64_t bytes, uint32_t block_size, int major, int minor)
{
	IOMedia * made = OSTypeAlloc(IOMedia);
	IOBlockStorageDevice * device = OSTypeAlloc(IOBlockStorageDevice);
	IOService * platform = IOService::getPlatform();

	if (made == NULL || device == NULL || platform == NULL || !made->init() || !device->init()) {
		OSSafeReleaseNULL(made);
		OSSafeReleaseNULL(device);
		return ENOMEM;
	}
	made->setName("HakiOS Media");
	made->setProperty(kIOBSDNameKey, bsd_name);
	made->setProperty(kIOBSDMajorKey, (unsigned long long)major, 32);
	made->setProperty(kIOBSDMinorKey, (unsigned long long)minor, 32);
	made->setProperty(kIOBSDUnitKey, 0ULL, 32);
	made->setProperty("Size", bytes, 64);
	made->setProperty("Preferred Block Size", (unsigned long long)block_size, 64);
	made->setProperty("Whole", true);
	made->setProperty("Leaf", false);
	made->setProperty("Writable", true);
	made->setProperty("Removable", false);
	made->setProperty("Ejectable", false);
	made->setProperty("Open", true);
	made->setProperty("Content", "GUID_partition_scheme");
	made->setProperty("Content Hint", "");
	if (!media_attach(device, platform) || !media_attach(made, device)) {
		made->release();
		device->release();
		return ENXIO;
	}
	media_volumes(made);
	made->release();        /* (the registry holds them) */
	device->release();
	IOLog("media: %s, %llu bytes in blocks of %u (MobileGestalt's TotalDiskCapacity)\n", bsd_name, bytes, block_size);
	return 0;
}
