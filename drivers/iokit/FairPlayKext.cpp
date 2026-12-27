/*
 * FairPlay's own driver, com.apple.driver.FairPlayIOKit, taken out of the iPhone's kernel and run in ours.
 *
 * Why. The phone's identity for an Apple Account (what akd sends as anisette) is made by adid, and adid does its
 * cryptography in this extension, through the user client com_apple_driver_FairPlayIOKitUserClient. The extension is
 * obfuscated from end to end: there is no writing it again. But it needs little of the kernel (memory, locks, AES, random
 * numbers, IOKit's classes), and it asks for all of it through pointers, so it runs here as it is.
 *
 * How. darwin/tools/fairplay_kext.py takes it out of the restore image's kernel when the small image is made, without
 * pointer authentication and with a name for each of its pointers to the kernel; the small image has it as
 * fw/FairPlayIOKit. Here it gets an address of the kernel's, its pointers are set, and its constructors and its service
 * are started as the kernel starts any extension's. Without the file there is no such service, and adid says so.
 *
 * The way of doing it, which function each pointer means, and what the AES accelerator below is asked for are the NamiOS
 * project's findings (github.com/DenialOfGravity/NamiOS, NamiFPKext.cpp). Theirs has the tables in the kernel and the
 * extension at Apple's addresses.
 */

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSString.h>
#include <libkern/crypto/aes.h>
#include <libkern/crypto/sha2.h>
#include <os/atomic_private.h>
extern "C" {
#include <arm/caches_internal.h>
}
#include <mach/vm_param.h>
#include <pexpert/device_tree.h>
#include <vm/vm_kern_xnu.h>

#include "MiniDrivers.h"

extern "C" void hakios_tl(const char * format, ...) __printflike(1, 2);
extern "C" const uint8_t * hakios_image_file(const char * dir, const char * name, uint64_t * size, int * disk_out);
extern "C" void hakios_image_file_done(const uint8_t * data);
/* osfmk/arm/pmap/pmap.c: wired memory of the kernel's seen at VA too, with PROTECTION: the one way to code in the running
 * kernel */
extern "C" kern_return_t hakios_map_kernel_pages(vm_map_address_t va, vm_offset_t memory, vm_size_t size,
    vm_prot_t protection);

#define FAIRPLAY_FILE   "FairPlayIOKit"
#define fp_log(...)     hakios_tl("fairplay: " __VA_ARGS__)

/* ---- what the extension gets in place of a function of Apple's ------------------------------------------ */

/*
 * The typed allocators take a view of the caller's (struct kalloc_type_view), which Apple's kernel fills in as it starts,
 * for all of its extensions. Nobody fills these in: only the size in it is read (the 24 low bits at 0x2c).
 */
#define VIEW_SIZE(view) ((view)[11] & 0xffffff)

struct FairPlayObject : public OSObject {       /* (OSObject's operator delete is its family's alone) */
	static void
	free(void * memory, size_t size)
	{
		OSObject::operator delete(memory, size);
	}
};

extern "C" {
void *
hakios_fairplay_new(__unused const uint32_t * view, vm_size_t size)
{
	return OSObject::operator new(size);
}

void
hakios_fairplay_delete(__unused const uint32_t * view, void * memory, vm_size_t size)
{
	FairPlayObject::free(memory, size);
}

void *
hakios_fairplay_alloc(const uint32_t * view)
{
	return VIEW_SIZE(view) != 0 ? IOMallocZeroData(VIEW_SIZE(view)) : NULL;
}

void
hakios_fairplay_free(const uint32_t * view, void * memory)
{
	if (memory != NULL) {
		IOFreeData(memory, VIEW_SIZE(view));
	}
}

void *
hakios_fairplay_alloc_var(__unused const uint32_t * view, vm_size_t size)
{
	return size != 0 ? IOMallocZeroData(size) : NULL;
}

void
hakios_fairplay_free_var(__unused const uint32_t * view, void * memory, vm_size_t size)
{
	if (memory != NULL) {
		IOFreeData(memory, size);
	}
}

/* A function of Apple's whose name is not known. The extension's file has a stub for each, which says which one it is. */
uint64_t
hakios_fairplay_missing(uint64_t a, uint64_t b, uint64_t c, uint64_t d, __unused uint64_t e, __unused uint64_t f,
    __unused uint64_t g, uint64_t name)
{
	fp_log("function %llu of fairplay_kext.names is not known, answered 0 (%#llx %#llx %#llx %#llx, from %p)\n", name,
	    a, b, c, d, __builtin_return_address(0));
	return 0;
}

extern const uint8_t hakios_fairplay_zero[64];
const uint8_t hakios_fairplay_zero[64] = {};
}

/* ---- the names -------------------------------------------------------------------------------------------- */

#define TABLE(name, symbol)     extern "C" void * const fp_table_ ## name[] __asm(symbol)
TABLE(OSObject, "__ZTV8OSObject");
TABLE(OSMetaClass, "__ZTV11OSMetaClass");
TABLE(IORegistryEntry, "__ZTV15IORegistryEntry");
TABLE(IOService, "__ZTV9IOService");
TABLE(IOUserClient, "__ZTV12IOUserClient");
TABLE(IOMemoryDescriptor, "__ZTV18IOMemoryDescriptor");

static const struct {
	const char *    name;
	void * const *  table;
} fpClasses[] = {
	{ "OSObject", fp_table_OSObject },
	{ "OSMetaClass", fp_table_OSMetaClass },
	{ "IORegistryEntry", fp_table_IORegistryEntry },
	{ "IOService", fp_table_IOService },
	{ "IOUserClient", fp_table_IOUserClient },
	{ "IOMemoryDescriptor", fp_table_IOMemoryDescriptor },
};

/* each symbol under a name of its own, so that no declaration of the headers is in the way */
#define FAIRPLAY_SYMBOLS(X) \
	X(0, "_IOFreeAligned") X(1, "_IOFreeData") X(2, "_IOLockAlloc") X(3, "_IOLockFree") X(4, "_IOLockSleep") \
	X(5, "_IOLockWakeup") X(6, "_IOLog") X(7, "_IOLogv") X(8, "_IOMallocAligned_external") \
	X(9, "_IOMallocData_external") X(10, "_IOMalloc_external") X(11, "_IORWLockAlloc") X(12, "_IORWLockFree") \
	X(13, "_NDR_record") X(14, "___stack_chk_fail") X(15, "___stack_chk_guard") \
	X(16, "__ZN11OSMetaClassC2EPKcPKS_j") X(17, "__ZN11OSMetaClassD2Ev") X(18, "__ZN12IOUserClient10gMetaClassE") \
	X(19, "__ZN12IOUserClient21copyClientEntitlementEP4taskPKc") X(20, "__ZN12IOUserClientC2EPK11OSMetaClass") \
	X(21, "__ZN12IOUserClientD2Ev") X(22, "__ZN15OSMetaClassBase12safeMetaCastEPKS_PK11OSMetaClass") \
	X(23, "__ZN18IOMemoryDescriptor16withAddressRangeEyyjP4task") \
	X(24, "__ZN24IOBufferMemoryDescriptor17inTaskWithOptionsEP4taskjmm") X(25, "__ZN6OSData9metaClassE") \
	X(26, "__ZN8OSObject10gMetaClassE") X(27, "__ZN8OSObjectC2EPK11OSMetaClass") X(28, "__ZN8OSObjectD2Ev") \
	X(29, "__ZN8OSString9metaClassE") X(30, "__ZN9IOService10gMetaClassE") \
	X(31, "__ZN9IOService14waitForServiceEP12OSDictionaryP13mach_timespec") \
	X(32, "__ZN9IOService15serviceMatchingEPKcP12OSDictionary") X(33, "__ZN9IOServiceC2EPK11OSMetaClass") \
	X(34, "__ZN9IOServiceD2Ev") X(35, "__ZNK11OSMetaClass19instanceConstructedEv") X(36, "_aes_decrypt_cbc") \
	X(37, "_aes_decrypt_key") X(38, "_aes_encrypt_cbc") X(39, "_aes_encrypt_key") X(40, "_gIOServicePlane") \
	X(41, "_kOSBooleanTrue") X(42, "_kernel_task") X(43, "_lck_mtx_lock") X(44, "_lck_mtx_unlock") \
	X(45, "_lck_rw_done") X(46, "_lck_rw_lock_exclusive") X(47, "_lck_rw_lock_shared") X(48, "_memmove") \
	X(49, "_memset") X(50, "_ml_set_interrupts_enabled") X(51, "_page_shift") X(52, "_random") X(53, "_read_random") \
	X(54, "_strlen") X(55, "_sysctlbyname") X(56, "_hakios_fairplay_new") X(57, "_hakios_fairplay_delete") \
	X(58, "_hakios_fairplay_alloc") X(59, "_hakios_fairplay_free") X(60, "_hakios_fairplay_alloc_var") \
	X(61, "_hakios_fairplay_free_var") X(62, "_hakios_fairplay_missing") X(63, "_hakios_fairplay_zero")

#define DECLARE(n, symbol)      extern "C" char fp_symbol_ ## n[] __asm(symbol);
#define ENTRY(n, symbol)        { symbol, fp_symbol_ ## n },
FAIRPLAY_SYMBOLS(DECLARE)

static const struct {
	const char *    name;
	char *          symbol;
} fpSymbols[] = { FAIRPLAY_SYMBOLS(ENTRY) };

/* "_symbol", "CLASS[n]" (method n) or "CLASS[]" (the table itself, as an object's first word is not: with its header) */
static uint64_t
fairplayLookUp(const char * name)
{
	const char * bracket = strchr(name, '[');

	if (bracket == NULL) {
		for (size_t i = 0; i < sizeof(fpSymbols) / sizeof(fpSymbols[0]); i++) {
			if (strcmp(name, fpSymbols[i].name) == 0) {
				return (uint64_t) fpSymbols[i].symbol;
			}
		}
		return 0;
	}
	for (size_t i = 0; i < sizeof(fpClasses) / sizeof(fpClasses[0]); i++) {
		size_t length = strlen(fpClasses[i].name);

		if (length == (size_t)(bracket - name) && strncmp(name, fpClasses[i].name, length) == 0) {
			return bracket[1] == ']' ? (uint64_t) fpClasses[i].table :
			       (uint64_t) fpClasses[i].table[2 + strtoul(bracket + 1, NULL, 10)];
		}
	}
	return 0;
}

/* ---- the AES accelerator ----------------------------------------------------------------------------------- */

/*
 * An iPhone's AES engine, which the extension looks up by class: it encrypts what it keeps with keys that only the engine
 * has (the key's number: 0x89c for adid's own state). There is no such engine here and nobody else reads what is
 * encrypted: the keys are made from this unit's own numbers, so that they are the same at every boot and different
 * on every phone. What the extension calls is method 170 of the table (performAES) and 172 (capabilities).
 */
struct FairPlayAESKey {
	uint32_t        bits;           /* (128, 192, 256; or its bytes) */
	uint8_t         key[32];
	uint32_t        number;         /* bit 31: KEY is wrapped */
	uint32_t        moreSize;
	uint8_t         more[32];       /* (only with a number that has them) */
};

#define AES_KEY_WRAPPED         0x80000000u
#define AES_KEY_WITH_MORE       3000            /* KEY and MORE together */

class IOAESAccelerator : public IOService
{
	OSDeclareDefaultStructors(IOAESAccelerator);

public:
	virtual IOReturn method168(void);
	virtual IOReturn method169(void);
	virtual IOReturn performAES(IOMemoryDescriptor * from, IOMemoryDescriptor * to, IOByteCount length, void * iv,
	    uint32_t operation, FairPlayAESKey * key);
	virtual IOReturn method171(void);
	virtual uint32_t capabilities(void);
};

OSDefineMetaClassAndStructors(IOAESAccelerator, IOService);

IOReturn
IOAESAccelerator::method168(void)
{
	fp_log("the AES engine's method 168 is asked for: not known\n");
	return kIOReturnUnsupported;
}

IOReturn
IOAESAccelerator::method169(void)
{
	fp_log("the AES engine's method 169 is asked for: not known\n");
	return kIOReturnUnsupported;
}

IOReturn
IOAESAccelerator::method171(void)
{
	fp_log("the AES engine's method 171 is asked for: not known\n");
	return kIOReturnUnsupported;
}

uint32_t
IOAESAccelerator::capabilities(void)
{
	return 0x1d;            /* (as the iPhone's engine says) */
}

/* this unit's numbers: what the loader told the kernel it is (/chosen unique-chip-id, the serial number) */
static void
fairplayUnit(SHA256_CTX * hash)
{
	static const char * const names[][2] = {
		{ "/chosen", "unique-chip-id" }, { "/", "serial-number" },
	};

	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		DTEntry entry;
		void const * value;
		unsigned int size;

		if (SecureDTLookupEntry(NULL, names[i][0], &entry) == kSuccess &&
		    SecureDTGetProperty(entry, names[i][1], &value, &size) == kSuccess) {
			SHA256_Update(hash, value, size);
		}
	}
}

static int
fairplayKey(const FairPlayAESKey * key, uint8_t out[32])
{
	int size = (int)(key->bits >= 128 ? key->bits / 8 : key->bits);
	uint32_t number = key->number & ~AES_KEY_WRAPPED;
	uint32_t more = 0;
	bool given = false;

	size = size <= 16 ? 16 : size <= 24 ? 24 : 32;
	for (int i = 0; i < size; i++) {
		given = given || key->key[i] != 0;
	}
	if ((key->number & AES_KEY_WRAPPED) != 0 || (number == AES_KEY_WITH_MORE && key->moreSize >= sizeof(key->more))) {
		more = key->moreSize < sizeof(key->more) ? key->moreSize : (uint32_t) sizeof(key->more);
	} else if (given) {
		memcpy(out, key->key, (size_t) size);           /* the caller's own key */
		return size;
	}

	static const char label[] = "hakios fairplay aes";
	SHA256_CTX hash;

	SHA256_Init(&hash);
	SHA256_Update(&hash, label, sizeof(label));
	fairplayUnit(&hash);
	SHA256_Update(&hash, &key->number, sizeof(key->number));
	SHA256_Update(&hash, key->key, (size_t) size);
	SHA256_Update(&hash, &more, sizeof(more));
	SHA256_Update(&hash, key->more, more);
	SHA256_Final(out, &hash);
	return size;
}

static bool
fairplayAES(const uint8_t * in, uint8_t * out, unsigned blocks, uint8_t iv[16], uint32_t operation, const uint8_t * key,
    int size)
{
	static const uint8_t zero[16] = {};
	bool ok;

	if (operation == 1 || operation == 3) {
		aes_decrypt_ctx context;

		ok = aes_decrypt_key(key, size, &context) == 0;
		if (operation == 1) {
			ok = ok && aes_decrypt_cbc(in, iv, blocks, out, &context) == 0;
			memcpy(iv, in + 16 * (blocks - 1), 16);
		} else {
			for (unsigned i = 0; ok && i < blocks; i++) {
				ok = aes_decrypt_cbc(in + 16 * i, zero, 1, out + 16 * i, &context) == 0;
			}
		}
		bzero(&context, sizeof(context));
		return ok;
	}

	aes_encrypt_ctx context;

	ok = aes_encrypt_key(key, size, &context) == 0;
	if (operation == 0) {
		ok = ok && aes_encrypt_cbc(in, iv, blocks, out, &context) == 0;
		memcpy(iv, out + 16 * (blocks - 1), 16);
	} else {
		for (unsigned i = 0; ok && i < blocks; i++) {
			if (operation == 2) {
				ok = aes_encrypt_cbc(in + 16 * i, zero, 1, out + 16 * i, &context) == 0;
				continue;
			}
			uint8_t stream[16];                     /* counter mode */

			ok = aes_encrypt_cbc(iv, zero, 1, stream, &context) == 0;
			for (int j = 0; j < 16; j++) {
				out[16 * i + j] = in[16 * i + j] ^ stream[j];
			}
			for (int j = 15; j >= 0 && ++iv[j] == 0; j--) {
			}
		}
	}
	bzero(&context, sizeof(context));
	return ok;
}

/* OPERATION: 0 and 1 CBC encrypt and decrypt, 2 and 3 ECB, 4 and 5 counter mode. The memory is the caller's, prepared. */
IOReturn
IOAESAccelerator::performAES(IOMemoryDescriptor * from, IOMemoryDescriptor * to, IOByteCount length, void * iv,
    uint32_t operation, FairPlayAESKey * key)
{
	static uint32_t calls;
	uint8_t aes[32], vector[16] = {};
	IOReturn ret = kIOReturnSuccess;

	if (from == NULL || to == NULL || key == NULL || length == 0 || length % 16 != 0 || length > (8 << 20) ||
	    operation > 5) {
		fp_log("AES: %llu bytes, operation %u: refused\n", (uint64_t) length, operation);
		return kIOReturnBadArgument;
	}
	uint8_t * data = (uint8_t *) IOMallocData(2 * length);
	if (data == NULL) {
		return kIOReturnNoMemory;
	}
	if (iv != NULL) {
		memcpy(vector, iv, sizeof(vector));
	}
	int size = fairplayKey(key, aes);

	if (from->readBytes(0, data, length) != length) {
		ret = kIOReturnIOError;
	} else if (!fairplayAES(data, data + length, (unsigned)(length / 16), vector, operation, aes, size)) {
		ret = kIOReturnError;
	} else if (to->writeBytes(0, data + length, length) != length) {
		ret = kIOReturnIOError;
	} else if (iv != NULL && operation != 2 && operation != 3) {
		memcpy(iv, vector, sizeof(vector));
	}
	if (os_atomic_inc(&calls, relaxed) <= 4 || ret != kIOReturnSuccess) {
		fp_log("AES: %llu bytes, operation %u, key %#x of %u: %#x\n", (uint64_t) length, operation, key->number,
		    key->bits, ret);
	}
	bzero(aes, sizeof(aes));
	bzero(data, 2 * length);
	IOFreeData(data, 2 * length);
	return ret;
}

/* ---- the loader --------------------------------------------------------------------------------------------- */

/* the file (darwin/tools/fairplay_kext.py) */
struct FairPlayFile {
	char            magic[8];
	uint32_t        format, segments, rebases, binds, names, namesSize;
	uint64_t        span, constructor, constructors, body;
};
struct FairPlaySegment {
	uint64_t        offset, size, stored;
	uint32_t        protection, zero;
};
struct FairPlayBind {
	uint32_t        at, name;
};

#define FAIRPLAY_FORMAT         1
#define FAIRPLAY_SEGMENTS       8

static struct {
	uint64_t        offset, size;   /* in pages */
	uint8_t *       memory;         /* the same, where the kernel may write it */
} fpMapped[FAIRPLAY_SEGMENTS];

/* (some of the extension's pointers lie at a multiple of four only) */
struct __attribute__((packed, aligned(4))) FairPlayPointer {
	uint64_t        value;
};

/* where the pointer at offset AT of the extension is written, or NULL */
static FairPlayPointer *
fairplayPointer(uint32_t segments, uint64_t at)
{
	for (uint32_t i = 0; i < segments; i++) {
		if (at % 4 == 0 && at >= fpMapped[i].offset && at - fpMapped[i].offset <= fpMapped[i].size - 8) {
			return (FairPlayPointer *)(void *)(fpMapped[i].memory + (at - fpMapped[i].offset));
		}
	}
	return NULL;
}

/* The extension put at an address of the kernel's, its pointers set: that address, or 0 (said why). */
static uint64_t
fairplayMap(const uint8_t * file, uint64_t size, const FairPlayFile * head)
{
	const FairPlaySegment * segments = (const FairPlaySegment *)(const void *)(head + 1);
	uint64_t tables = sizeof(*head) + head->segments * sizeof(*segments);
	uint64_t need = tables + head->rebases * 4ull + head->binds * sizeof(FairPlayBind) + head->namesSize;

	if (size < sizeof(*head) || memcmp(head->magic, "HKFPKEXT", 8) != 0 || head->format != FAIRPLAY_FORMAT ||
	    head->segments == 0 || head->segments > FAIRPLAY_SEGMENTS || head->names > 4096 || need > head->body ||
	    head->body > size || head->namesSize == 0 || head->span == 0 || head->span > (1ull << 30) ||
	    head->span % PAGE_SIZE != 0) {
		fp_log("%s is not a file of this kernel's (format %u)\n", FAIRPLAY_FILE, FAIRPLAY_FORMAT);
		return 0;
	}
	const uint32_t * rebases = (const uint32_t *)(const void *)(file + tables);
	const FairPlayBind * binds = (const FairPlayBind *)(const void *)(rebases + head->rebases);
	const char * names = (const char *)(binds + head->binds);

	/* the names first: with one that this kernel has not got there is nothing to begin */
	uint64_t * values = IONewZeroData(uint64_t, head->names);
	const char * name = names, * end = names + head->namesSize;
	uint32_t unknown = 0;

	if (values == NULL || end[-1] != 0) {
		return 0;
	}
	for (uint32_t i = 0; i < head->names; i++, name += strlen(name) + 1) {
		if (name >= end) {
			unknown++;
			break;
		}
		if (name[0] != '?' && (values[i] = fairplayLookUp(name)) == 0) {
			fp_log("this kernel has no %s\n", name);
			unknown++;
		}
	}

	/* room for all of it: the segments keep their distances, what lies between them stays empty */
	vm_offset_t base = 0;
	if (unknown != 0 || kmem_alloc(kernel_map, &base, head->span, (kma_flags_t)(KMA_VAONLY | KMA_PERMANENT),
	    VM_KERN_MEMORY_KEXT) != KERN_SUCCESS) {
		fp_log("%u names missing, or no room for %llu bytes\n", unknown, head->span);
		IODeleteData(values, uint64_t, head->names);
		return 0;
	}

	bool ok = true;
	uint64_t at = head->body;
	for (uint32_t i = 0; ok && i < head->segments; i++) {
		const FairPlaySegment * segment = &segments[i];
		vm_offset_t memory = 0;

		fpMapped[i].offset = trunc_page_64(segment->offset);
		fpMapped[i].size = round_page_64(segment->offset + segment->size) - fpMapped[i].offset;
		ok = segment->stored <= segment->size && segment->stored <= size - at && segment->offset < head->span &&
		    fpMapped[i].size <= head->span - fpMapped[i].offset &&
		    kmem_alloc(kernel_map, &memory, fpMapped[i].size, (kma_flags_t)(KMA_ZERO | KMA_DATA | KMA_PERMANENT),
		    VM_KERN_MEMORY_KEXT) == KERN_SUCCESS;
		if (ok) {
			fpMapped[i].memory = (uint8_t *) memory;
			memcpy(fpMapped[i].memory + (segment->offset - fpMapped[i].offset), file + at, segment->stored);
			at += segment->stored;
		}
	}
	for (uint32_t i = 0; ok && i < head->rebases; i++) {
		FairPlayPointer * pointer = fairplayPointer(head->segments, rebases[i]);

		if ((ok = pointer != NULL)) {
			pointer->value += base;
		}
	}
	for (uint32_t i = 0; ok && i < head->binds; i++) {
		FairPlayPointer * pointer = fairplayPointer(head->segments, binds[i].at);

		if ((ok = pointer != NULL && binds[i].name < head->names)) {
			pointer->value = values[binds[i].name];
		}
	}
	IODeleteData(values, uint64_t, head->names);
	if (!ok) {
		fp_log("the file does not fit together\n");
		return 0;
	}

	/* and now to be seen where it runs: the code to be run and not written, the constants to be read */
	for (uint32_t i = 0; ok && i < head->segments; i++) {
		flush_dcache((vm_offset_t) fpMapped[i].memory, (unsigned) fpMapped[i].size, FALSE);
		ok = hakios_map_kernel_pages(base + fpMapped[i].offset, (vm_offset_t) fpMapped[i].memory, fpMapped[i].size,
		    (vm_prot_t) segments[i].protection) == KERN_SUCCESS;
	}
	InvalidatePoU_Icache();
	if (!ok) {
		fp_log("its pages cannot be mapped\n");
		return 0;
	}
	return base;
}

static bool
fairplayStart(IOService * service, IOService * resources, const char * name)
{
	OSDictionary * properties = OSDictionary::withCapacity(2);
	OSString * client = OSString::withCString("com_apple_driver_FairPlayIOKitUserClient");
	bool ok = false;

	if (service != NULL && properties != NULL && client != NULL) {
		properties->setObject(kIOUserClientClassKey, client);
		if (service->init(properties) && service->attach(resources)) {
			ok = service->start(resources);
			if (!ok) {
				service->detach(resources);
			}
		}
	}
	OSSafeReleaseNULL(client);
	OSSafeReleaseNULL(properties);
	if (!ok) {
		fp_log("%s does not start\n", name);
	}
	return ok;
}

/* The small image is there once the kernel has made its memory disks, a moment after IOKit's start: waited for. */
static void
fairplayThread(__unused void * parameter, __unused wait_result_t result)
{
	uint64_t size = 0;
	const uint8_t * file = NULL;
	IOService * resources = IOService::getResourceService();

	for (int i = 0; i < 300 && (file = hakios_image_file("fw", FAIRPLAY_FILE, &size, NULL)) == NULL; i++) {
		IOSleep(100);
	}
	if (file == NULL || resources == NULL) {
		fp_log("the small image has no fw/%s: no identity from adid\n", FAIRPLAY_FILE);
		return;
	}

	uint64_t base = fairplayMap(file, size, (const FairPlayFile *)(const void *) file);
	FairPlayFile head = {};

	if (base != 0) {
		head = *(const FairPlayFile *)(const void *) file;
	}

	hakios_image_file_done(file);
	if (base != 0) {
		const uint64_t * constructor = (const uint64_t *)(base + head.constructor);
		/* (its classes are entered as the kernel's own: no extension of that name is known to OSKext) */
		void * classes = OSMetaClass::preModLoad(kOSKextKernelIdentifier);

		for (uint64_t i = 0; i < head.constructors; i++) {
			((void (*)(void)) constructor[i])();
		}
		OSReturn entered = OSMetaClass::postModLoad(classes);
		IOAESAccelerator * engine = OSTypeAlloc(IOAESAccelerator);

		if (entered == kOSReturnSuccess && fairplayStart(engine, resources, "the AES engine")) {
			engine->registerService();
			OSObject * object = OSMetaClass::allocClassWithName("com_apple_driver_FairPlayIOKit");

			if (fairplayStart(OSDynamicCast(IOService, object), resources, "com_apple_driver_FairPlayIOKit")) {
				fp_log("the iPhone's driver is up at %#llx (%llu bytes)\n", base, size);
			}
			OSSafeReleaseNULL(object);
		} else {
			fp_log("its classes: %#x\n", entered);
		}
		OSSafeReleaseNULL(engine);
	}
}

void
FairPlayKextStart(void)
{
	thread_t thread;

	if (kernel_thread_start(fairplayThread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
