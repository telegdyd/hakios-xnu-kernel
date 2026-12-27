/*
 * GenericARMPE: a minimal platform expert for non-Apple ARMv8 boards.
 *
 * On Apple hardware the platform expert comes from a closed kext
 * (AppleARMPlatform). Without one, IOKit falls through to IOPanicPlatform
 * ("Unable to find driver for this platform"). This class is the least that
 * lets IOKit start on a board described by a loader-built device tree:
 * it publishes the device-tree nodes as nubs and names the machine.
 */
extern "C" {
#include <pexpert/pexpert.h>

#include <pexpert/arm64/board_config.h>
#include <kern/cpu_number.h>
}
#include <machine/machine_routines.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOCPU.h>
#include <IOKit/IOPlatformActions.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/pwr_mgt/IOPMPrivate.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

#include "MiniDrivers.h"
#include "build_date.h"

extern "C" {
void ml_cpu_init_completed(void);      /* osfmk/arm64/machine_routines.c: every processor started (the scheduler's) */
kern_return_t processor_start(processor_t processor);
kern_return_t processor_exit(processor_t processor);
extern uint32_t processor_avail_count;
int hakios_sleep_wait(uint32_t seconds, uint32_t *woken_by, uint64_t *asleep_ns, uint32_t *pets);    /* psci_idle.c */
extern uint32_t hakios_sleep_pet_seconds;                                                               /* psci_idle.c */
size_t hakios_sleep_deep_text(char *buf, size_t size);                                                  /* psci_idle.c */
void hakios_sleep_keep_lpis(bool keep);                                                                 /* psci_idle.c */
int hakios_ufs_sleep_prepare(unsigned ms, int *why) __attribute__((weak));                              /* ufshc_power.h */
bool hakios_soc_sleep_records(uint32_t count[3], uint64_t ms[3]) __attribute__((weak));                 /* soc_sleep.c */
size_t hakios_soc_sleep_arc_delta(bool start, char *buf, size_t size) __attribute__((weak));             /* soc_sleep.c */
size_t hakios_soc_cx_watch(bool start, char *buf, size_t size) __attribute__((weak));                    /* soc_sleep.c */
bool hakios_mpss_sleep_stats(uint32_t *count, uint64_t *ticks, bool *asleep) __attribute__((weak));     /* mpss.c */
size_t hakios_soc_subsys_sleep(bool start, char *buf, size_t size) __attribute__((weak));               /* soc_sleep.c */
size_t hakios_soc_ddr_votes(char *buf, size_t size) __attribute__((weak));                              /* soc_sleep.c */
int lx_doze_for_sleep(unsigned ms);                                                                     /* lx_80211.c */
void lx_doze_sleep_over(void);
void lx_doze_slept(unsigned long long ns) __attribute__((weak));                                        /* lx_80211.c */
unsigned lx_rx_ours_ms(void) __attribute__((weak));                                                     /* lx_80211.c */
int hakios_soc_pcie0_settle(unsigned maxMs, unsigned ageMs, bool (*calledOff)(void)) __attribute__((weak));     /* soc_sleep.c */
void hakios_soc_sleep_spans_begin(uint32_t limit) __attribute__((weak));                                 /* soc_sleep.c */
uint32_t hakios_soc_sleep_spans(char *buf, size_t size) __attribute__((weak));                           /* soc_sleep.c */
uint32_t hakios_buttons_power_presses(void) __attribute__((weak));                                       /* buttons.c */
size_t hakios_soc_lpm_mon_raw(char *buf, size_t size) __attribute__((weak));                            /* soc_sleep.c */
size_t hakios_sleep_deep_one(char *buf, size_t size) __attribute__((weak));                             /* psci_idle.c */
void hakios_wifi_rx_ours(void);                                                                         /* lx.c's lx_os_rx_ours() */
int hakios_gpu_sleep_now(void) __attribute__((weak));                                                   /* BoardGPU.cpp */
uint32_t hakios_adsp_wake_intid(void) __attribute__((weak));
extern "C" void hakios_slpi_awake(bool) __attribute__((weak));
extern "C" void hakios_battmgr_woke(uint64_t sleptMs, uint64_t wokeAt) __attribute__((weak));   /* adsp.c: the battery's current in the sleep */
extern "C" void hakios_llcc_sleep(bool) __attribute__((weak));       /* llcc.c: the system cache off for the sleep */
extern "C" void hakios_adsp_note_sleep(void) __attribute__((weak));
extern "C" void hakios_mpss_note_sleep(void) __attribute__((weak));                                            /* mpss.c */                                            /* adsp.c */
extern "C" void hakios_adsp_note_wake(bool by_dsp) __attribute__((weak));                                            /* adsp.c */
uint32_t hakios_usb_wake_intid(void) __attribute__((weak));                                             /* usb_net.c */
int hakios_sound_sleep_prepare(void) __attribute__((weak));                                             /* sound.c */
extern "C" void hakios_charger_arrived(void);
static IOService * gThePE;              /* (start(): the device requestUserActive() names) */
static thread_call_t gRxCall;           /* (start(): the "hakios wifi rx" assertion's, rxHold() below) */
static void rxHold(thread_call_param_t, thread_call_param_t);
static void alarmsRegister(IOService * pe);
static void cpusReady(thread_call_param_t, thread_call_param_t);
static long hwSeconds(void);
static void scheduledWake(void);
static void registerWakeSettings(void);
/*
 * Boot-arg syssleep: 1 (the default) the system sleeps by suspending to idle (sleepKernel()); 2 Apple's way, every
 * processor but the boot one switched off and that one waiting in psci_smp.c (IOCPUSleepKernel()); 0 not at all
 * (iokit/Kernel/IOPMrootDomain.cpp).
 */
static uint32_t gSleepMode = 1;
static bool gSleepingDeep;              /* IOCPUSleepKernel() under way: quiesceCPU() puts processors to sleep */
void loader_log_line(const char *line);

/* osfmk/arm64/psci_smp.c and gic_v3_irq.c */
void psci_smp_init(void);
int psci_smp_boot_cpu_number(void);     /* (the kernel's master_cpu is never set on this kernel: it stays -1) */
kern_return_t psci_smp_start_cpu(int cpu);
void psci_smp_cpu_running(void);
void psci_smp_cpu_unplug(void) __dead2;
void psci_smp_cpu_sleep(void) __dead2;          /* syssleep=2: Apple's way, IOCPUSleepKernel() */
void psci_smp_sleep_boot_cpu(void) __dead2;
/* the scheduler knows every processor (ml_cpu_init_completed()): the system may sleep (iokit/Kernel/IOPMrootDomain.cpp) */
bool hakios_cpus_ready;
extern uint64_t psci_sleep_wake_at;
void psci_smp_set_screen_off_cores(uint64_t cores);
uint64_t psci_smp_cores_up(void);
size_t hakios_wakes_text(char *buf, size_t size);
size_t hakios_idle_text(char *buf, size_t size);
extern uint32_t hakios_screen_slow;
extern uint64_t psci_smp_screen_off_cores;
void gic_v3_irq_signal(uint32_t phys_id);

/* the kernel's version string, with the date it was built (libkern/version.h, which the build makes from a template) */
extern const char version[];
void psci_idle_init(void);
void psci_idle_notify(cpu_id_t cpu_id, boolean_t enter, uint64_t *new_timeout_ticks);
}

/*
 * GenericARMCPU: registers a device-tree CPU node with the kernel. The closed
 * AppleARMCPU driver does this on Apple hardware; without it the kernel waits
 * forever for the CPU count (ml_wait_max_cpus) and never calls
 * cpu_machine_init() on the boot processor.
 *
 * The other processors are started through the firmware (PSCI CPU_ON, see
 * osfmk/arm64/psci_smp.c) and signalled with interrupts of the GIC
 * (osfmk/arm64/gic_v3_irq.c). How many there are is the device tree's and the
 * boot-arg cpus=N's to say (ml_parse_cpu_topology()); with one, nothing of
 * that is used.
 */
class GenericARMCPU : public IOCPU
{
	OSDeclareDefaultStructors(GenericARMCPU);

	uint32_t physID;        /* the device tree's "reg": the low affinity fields of the core's MPIDR */

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual void initCPU(bool boot) APPLE_KEXT_OVERRIDE;
	virtual void quiesceCPU(void) APPLE_KEXT_OVERRIDE;
	virtual kern_return_t startCPU(vm_offset_t start_paddr, vm_offset_t arg_paddr) APPLE_KEXT_OVERRIDE;
	virtual void haltCPU(void) APPLE_KEXT_OVERRIDE;
	virtual void signalCPU(IOCPU * target) APPLE_KEXT_OVERRIDE;
	virtual const OSSymbol * getCPUName(void) APPLE_KEXT_OVERRIDE;

	static int cpuNumberOfNub(IOService * nub);
	void run(void);
};

OSDefineMetaClassAndStructors(GenericARMCPU, IOCPU);

/* The kernel's number for the processor of a /cpus node, -1 if it is not to be used (boot-arg cpus=N). */
int
GenericARMCPU::cpuNumberOfNub(IOService * nub)
{
	OSData * reg = OSDynamicCast(OSData, nub->getProperty("reg"));

	if (nub->getProperty("state") == NULL || reg == NULL || reg->getLength() < sizeof(uint32_t)) {
		return -1;
	}
	return ml_get_cpu_number(*(const uint32_t *)reg->getBytesNoCopy());
}

/* Registers the processor; run() starts it. */
bool
GenericARMCPU::start(IOService * provider)
{
	ml_processor_info_t info;
	perfmon_interrupt_handler_func pmi_handler = NULL;
	int cpu = cpuNumberOfNub(provider);

	if (cpu < 0 || !IOCPU::start(provider)) {
		return false;
	}
	const ml_topology_cpu_t * topology = &ml_get_topology_info()->cpus[cpu];

	physID = topology->phys_id;
	setCPUNumber((UInt32)cpu);

	bzero(&info, sizeof(info));
	info.cpu_id = (cpu_id_t)this;
	info.log_id = getCPUNumber();
	info.phys_id = physID;
	info.cluster_id = topology->cluster_id;
	info.cluster_type = topology->cluster_type;
	info.processor_idle = psci_idle_notify;         /* the idle states (psci_smp.c): around cpu_idle()'s WFI */
	/*
	 * Before it is registered: registering starts it, and it says it runs (initCPU()) before ml_processor_register()
	 * returns -- set after, this took that back, and IOKit believed no processor ran: IOCPUSleepKernel() would have left
	 * them all running into the system's sleep, and the scheduler was never told they were up (cpusReady()).
	 */
	setCPUState(kIOCPUStateUninitalized);
	if (ml_processor_register(&info, &machProcessor, &ipi_handler, &pmi_handler) != KERN_SUCCESS) {
		IOLog("GenericARMCPU: ml_processor_register failed\n");
		return false;
	}
	registerService();
	IOLog("GenericARMCPU: cpu %u (phys id 0x%x) registered\n", (unsigned)getCPUNumber(), physID);
	return true;
}

/*
 * The boot processor: runs cpu_machine_init() -> initCPU(true) on it, right here.
 * Any other: cpu_start() -> startCPU(), and the new core comes to initCPU() by itself.
 */
void
GenericARMCPU::run(void)
{
	processor_start(machProcessor);
}

/* On the processor itself, with its interrupts off, when it joins (or rejoins) the scheduler. */
void
GenericARMCPU::initCPU(bool boot)
{
	/* The interrupt controller and timer were set up in arm_init / arm_init_cpu (pe_init_fiq). */
	setCPUState(kIOCPUStateRunning);
	if (ml_get_cpu_count() > 1) {
		psci_smp_cpu_running();
		/*
		 * A processor takes no signals until it has handled an interrupt for one
		 * (cpu_signal_handler() lifts SIGPdisabled), and until then it does not go to
		 * sleep when idle either: send it its first.
		 */
		gic_v3_irq_signal(physID);
	}
}

/*
 * On the processor itself, at the end of processor_exit(): it is switched off, and may be started again (while the
 * display is off, psci_smp.c's screen_off_cores). In Apple's way of sleeping (syssleep=2, cpu_sleep()) it is to stop
 * until the system wakes; the boot processor comes here only then (IOCPUSleepKernel(), the last processor to go): it
 * sleeps in osfmk/arm64/psci_smp.c and goes from there the way Apple's take on waking (arm_init_cpu()).
 */
void
GenericARMCPU::quiesceCPU(void)
{
	if (getCPUNumber() != (UInt32)psci_smp_boot_cpu_number()) {
		setCPUState(kIOCPUStateStopped);
		if (gSleepingDeep) {
			psci_smp_cpu_sleep();
		}
		psci_smp_cpu_unplug();
	}
	if (gSleepingDeep) {
		scheduledWake();
		psci_smp_sleep_boot_cpu();
	}
}

kern_return_t
GenericARMCPU::startCPU(vm_offset_t start_paddr, vm_offset_t arg_paddr)
{
	return psci_smp_start_cpu((int)getCPUNumber());
}

void
GenericARMCPU::haltCPU(void)
{
	if (gSleepingDeep) {
		char line[100];

		/* (IOCPUSleepKernel(), for each processor before processor_sleep(): the loader's log has where a sleep got to) */
		snprintf(line, sizeof(line), "hakios: sleep: cpu %u to go%s\n", (unsigned)getCPUNumber(),
		    getCPUNumber() == (UInt32)psci_smp_boot_cpu_number() ? ", the boot processor, last" : "");
		loader_log_line(line);
	}
	if (getCPUNumber() != (UInt32)psci_smp_boot_cpu_number()) {
		processor_exit(machProcessor);
	}
}

void
GenericARMCPU::signalCPU(IOCPU * target)
{
	gic_v3_irq_signal(((GenericARMCPU *)target)->physID);
}

const OSSymbol *
GenericARMCPU::getCPUName(void)
{
	char name[32];
	snprintf(name, sizeof(name), "Primary%u", (unsigned)getCPUNumber());
	return OSSymbol::withCString(name);
}

/*
 * kern.hakios.screen_off_cores: the processors switched off while the display is off (boot-arg screen_off_cores, a bit
 * per processor number; 0: none). kern.hakios.cpus_up: the processors that are up now.
 */
SYSCTL_DECL(_kern_hakios);

static int
screenOffCoresSysctl(__unused struct sysctl_oid * oidp, __unused void * arg1, __unused int arg2, struct sysctl_req * req)
{
	uint64_t value = psci_smp_screen_off_cores;
	int error = sysctl_io_number(req, (long long)value, sizeof(value), &value, NULL);

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (value & (1ULL << psci_smp_boot_cpu_number())) {
		return EINVAL;
	}
	psci_smp_set_screen_off_cores(value);
	return 0;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, screen_off_cores, CTLTYPE_QUAD | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0,
    screenOffCoresSysctl, "QU", "the processors switched off while the display is off (screen_off_cores)");

static int
cpusUpSysctl(__unused struct sysctl_oid * oidp, __unused void * arg1, __unused int arg2, struct sysctl_req * req)
{
	uint64_t value = psci_smp_cores_up();

	return SYSCTL_OUT(req, &value, sizeof(value));
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, cpus_up, CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    cpusUpSysctl, "QU", "the processors that are up now, a bit per processor number");

/* kern.hakios.wakes: interrupts per processor and context switches per kernel thread, as text (psci_smp.c) */
#define WAKES_TEXT      196608  /* (with the wake diagnostics: under the 256 KB the readers ask with) */
#define IDLE_TEXT       4000    /* (sweetd's sysctl reads 4 KB) */

static int
wakesSysctl(__unused struct sysctl_oid * oidp, __unused void * arg1, __unused int arg2, struct sysctl_req * req)
{
	char * text = (char *)IOMallocData(WAKES_TEXT);
	int error;

	if (text == NULL) {
		return ENOMEM;
	}
	size_t length = hakios_wakes_text(text, WAKES_TEXT);
	error = SYSCTL_OUT(req, text, length + 1);
	IOFreeData(text, WAKES_TEXT);
	return error;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, wakes, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    wakesSysctl, "A", "interrupts per processor and context switches per kernel thread (STANDBY-PLAN.md)");

/* kern.hakios.idle: the display, the idle states and a line per processor of the same, under 4 KB */
static int
idleSysctl(__unused struct sysctl_oid * oidp, __unused void * arg1, __unused int arg2, struct sysctl_req * req)
{
	char * text = (char *)IOMallocData(IDLE_TEXT);
	int error;

	if (text == NULL) {
		return ENOMEM;
	}
	size_t length = hakios_idle_text(text, IDLE_TEXT);
	error = SYSCTL_OUT(req, text, length + 1);
	IOFreeData(text, IDLE_TEXT);
	return error;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, idle, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    idleSysctl, "A", "the display, the idle states, and each processor's power-downs (kern.hakios.wakes in brief)");

/*
 * kern.hakios.screen_off_test (root, write 1 / 0): the processors and the drivers' looks as if the display had gone off /
 * come on (what RequestPowerChange does, without the panel): for runs where nothing locks the screen.
 */
static int
screenOffTestSysctl(__unused struct sysctl_oid * oidp, __unused void * arg1, __unused int arg2, struct sysctl_req * req)
{
	int value = 0, error = sysctl_handle_int(oidp, &value, 0, req);

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (value < 0 || value > 1) {
		return EINVAL;
	}
	psci_smp_display(value == 0);
	return 0;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, screen_off_test, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0,
    screenOffTestSysctl, "I", "test: 1 as if the display had gone off, 0 come on (processors, drivers' looks)");

extern uint32_t psci_screen_off_steps;
SYSCTL_UINT(_kern_hakios, OID_AUTO, screen_off_slow, CTLFLAG_RW | CTLFLAG_LOCKED, &hakios_screen_slow, 0,
    "the drivers' loops look less often while the display is off (screen_off_slow)");
SYSCTL_UINT(_kern_hakios, OID_AUTO, screen_off_steps, CTLFLAG_RW | CTLFLAG_LOCKED, &psci_screen_off_steps, 0,
    "1: bring screen-off cores back in steps (core 0, 4 small, +1 big, all) by sustained load; 0: old all-or-nothing rule");

class GenericARMPE : public IODTPlatformExpert
{
	OSDeclareDefaultStructors(GenericARMPE);

public:
	virtual IOService * probe(IOService * provider, SInt32 * score) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual const char * deleteList(void) APPLE_KEXT_OVERRIDE;
	virtual const char * excludeList(void) APPLE_KEXT_OVERRIDE;
	virtual bool getMachineName(char * name, int maxLength) APPLE_KEXT_OVERRIDE;
	virtual long getGMTTimeOfDay(void) APPLE_KEXT_OVERRIDE;
	virtual void setGMTTimeOfDay(long secs) APPLE_KEXT_OVERRIDE;
	virtual void getUTCTimeOfDay(clock_sec_t * secs, clock_nsec_t * nsecs) APPLE_KEXT_OVERRIDE;
	virtual void setUTCTimeOfDay(clock_sec_t secs, clock_nsec_t nsecs) APPLE_KEXT_OVERRIDE;
	virtual void sleepKernel(void) APPLE_KEXT_OVERRIDE;
};

#define super IODTPlatformExpert

OSDefineMetaClassAndStructors(GenericARMPE, IODTPlatformExpert);

IOService *
GenericARMPE::probe(IOService * provider, SInt32 * score)
{
	/*
	 * IODTPlatformExpert::probe() wants an IONameMatch against the root
	 * node; this expert is the only one built in, so it takes any board.
	 */
	if (!IOPlatformExpert::probe(provider, score)) {
		return NULL;
	}
	return this;
}

/*
 * Every processor of the topology up: the scheduler is told so (ml_cpu_init_completed(), which AppleARMSMP calls once its
 * processors are registered and booted). Only then does the Edge scheduler build its policy between the clusters
 * (sched_edge_cpu_init_completed(): threads spill from the performance cores to the efficiency ones, weighted, never
 * back; realtime ones stay in their own kind of cluster), and the scheduler take charge of the cores' power -- without
 * which it refuses the system's sleep (panic "Attempting to sleep before all CPUS are registered" in
 * IOCPUSleepKernel()). It waits for every processor of the topology to finish starting and panics for one that does
 * not: so it is told only once each of them says it runs (initCPU()), looked at again every second for a minute, and
 * until then the system does not sleep (hakios_cpus_ready, iokit/Kernel/IOPMrootDomain.cpp).
 */
static GenericARMCPU * gCPUs[MAX_CPUS];

static void
cpusReady(thread_call_param_t, thread_call_param_t)
{
	static thread_call_t again;
	static unsigned int looks;
	unsigned int running = 0, topology = ml_get_topology_info()->max_cpu_id + 1;
	char states[MAX_CPUS + 1] = { };

	for (unsigned int number = 0; number < MAX_CPUS && number < topology; number++) {
		UInt32 state = gCPUs[number] != NULL ? gCPUs[number]->getCPUState() : kIOCPUStateUnregistered;

		states[number] = "-usR"[state < kIOCPUStateCount ? state : 0];
		running += state == kIOCPUStateRunning;
	}
	char line[200];

	looks++;
	if (running == topology) {
		ml_cpu_init_completed();
		hakios_cpus_ready = true;
		snprintf(line, sizeof(line), "GenericARMPE: all %u processors are running (%s): the scheduler is told\n", topology,
		    states);
		loader_log_line(line);
		return;
	}
	if (looks == 1 || looks == 60) {
		snprintf(line, sizeof(line), "GenericARMPE: %u of %u processors are running (%s: R running, s stopped, u not yet, "
		    "- none)%s\n", running, topology, states,
		    looks == 60 ? ": given up, the system does not sleep" : ": looked at again each second");
		loader_log_line(line);
	}
	if (looks < 60) {
		uint64_t deadline;

		if (again == NULL) {
			again = thread_call_allocate(cpusReady, NULL);
		}
		clock_interval_to_deadline(1, NSEC_PER_SEC, &deadline);
		thread_call_enter_delayed(again, deadline);
	}
}

bool
GenericARMPE::start(IOService * provider)
{
	if (!super::start(provider)) {
		return false;
	}
	gThePE = this;
	gRxCall = thread_call_allocate_with_options(rxHold, NULL, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
	IOLog("GenericARMPE: platform \"%s\"\n", provider->getName());
	/*
	 * The time of day is this platform expert's (getGMTTimeOfDay(): the loader's boot epoch), not an
	 * RTC driver's: say so, or bsd_init's IOKitInitializeTime() waits 30 seconds for an "IORTC" that
	 * never comes before it reads the calendar from here all the same.
	 */
	publishResource("IORTC", this);
	PE_parse_boot_argn("syssleep", &gSleepMode, sizeof(gSleepMode));
	if (gSleepMode == 2) {
		registerWakeSettings();
	} else {
		alarmsRegister(this);
	}

	/*
	 * super::start() published the /cpus children as nubs. Attach a CPU driver to each
	 * one the kernel has a number for, register them all -- that settles the CPU count --
	 * and then start them, the boot processor first.
	 */
	static GenericARMCPU * cpus[MAX_CPUS];        /* (static: the slower cores may be started later, see below) */
	unsigned int count = 0;
	OSIterator * iter = getChildIterator(gIOServicePlane);
	if (iter != NULL) {
		OSObject * obj;
		while ((obj = iter->getNextObject()) != NULL) {
			IOService * nub = OSDynamicCast(IOService, obj);
			int number = nub ? GenericARMCPU::cpuNumberOfNub(nub) : -1;

			if (number < 0 || number >= MAX_CPUS || cpus[number] != NULL) {
				continue;
			}
			GenericARMCPU * cpu = new GenericARMCPU;
			if (cpu != NULL && cpu->init() && cpu->attach(nub)) {
				if (cpu->start(nub)) {
					cpus[number] = cpu;     /* kept: the kernel has its address as the cpu's id */
					count++;
					continue;
				}
				cpu->detach(nub);
			}
			if (cpu != NULL) {
				cpu->release();
			}
		}
		iter->release();
	}
	int boot = psci_smp_boot_cpu_number();         /* (the boot processor's: the kernel's master_cpu stays -1 here) */

	if (boot >= 0 && boot < MAX_CPUS && cpus[boot] != NULL) {
		/* Unblocks everything that waits for the CPU count to be known. */
		ml_set_max_cpus(count);
		memcpy(gCPUs, cpus, sizeof(gCPUs));
		if (count > 1) {
			psci_smp_init();
			psci_idle_init();
		}
		/*
		 * Every processor runs from its registration on (ml_processor_register() boots it). Until 20 December the slower
		 * cores were to start 28 seconds later, for an earlier lock screen: of that only the wait below was left, and the
		 * scheduler was told of its processors 28 s into every boot. Till then its policy between the clusters does not
		 * exist (cpusReady()): no thread went from the fast cores' queue to the small ones, idle beside it.
		 */
		cpus[boot]->run();
		for (unsigned int number = 0; number < MAX_CPUS; number++) {
			if (cpus[number] != NULL && number != (unsigned int)boot) {
				cpus[number]->run();
			}
		}
		/*
		 * Every processor has been started: the scheduler's own bookkeeping of which are powered may begin (as
		 * AppleARMSMP says it), once each says it runs (cpusReady()). Until then it takes no request to power a core
		 * down or up, and screen_off_cores (psci_smp.c) was a no-op: the cores stayed up with the display off.
		 */
		uint64_t deadline;

		clock_interval_to_deadline(1, NSEC_PER_SEC, &deadline);
		thread_call_enter_delayed(thread_call_allocate(cpusReady, NULL), deadline);
		if (count > 1) {
			IOLog("GenericARMPE: %u of %u processors are running\n", processor_avail_count, count);
		}
	} else {
		/*
		 * The boot core's own node gave no CPU (no state or reg, or its start refused): nothing would ever say how many
		 * there are, and whatever waits in ml_wait_max_cpus() would wait for good, without a word. Said, and the count
		 * set all the same (the boot core runs whatever this says: it is the one running this).
		 */
		IOLog("GenericARMPE: THE BOOT PROCESSOR (%d) HAS NO CPU OBJECT: %u others made, none started\n", boot, count);
		ml_set_max_cpus(count ? count : 1);
	}

	/* BSD looks the platform expert up by class (IOSecureBSDRoot). */
	registerService();
	/*
	 * The clock is this platform expert (getGMTTimeOfDay below). IOKitInitializeTime waits up to 30 s for a
	 * resource "IORTC", which a real-time clock's driver publishes, before it sets the calendar: without it
	 * every boot of xnu-12377 stood still for those 30 s at "bsd_init: calling IOKitInitializeTime".
	 */
	publishResource("IORTC", this);

	/*
	 * Boot-arg iokit_busy=S: S seconds after this, the services that are still busy -- matching, starting or
	 * waiting -- with their busy count, and the registry root's. iOS's configd makes the network's default
	 * configuration only once the registry is quiet (its InterfaceNamer waits up to 300 s otherwise); this
	 * says what keeps it from being so. (printf: on the console, which the loader keeps whole, where the
	 * kernel's message buffer has lost its first minutes by the end of a run.)
	 */
	uint32_t busy_after = 0;
	if (PE_parse_boot_argn("iokit_busy", &busy_after, sizeof(busy_after)) && busy_after != 0) {
		static thread_call_t busy_call;
		uint64_t deadline;

		busy_call = thread_call_allocate([](thread_call_param_t, thread_call_param_t) {
			IORegistryIterator * iter = IORegistryIterator::iterateOver(gIOServicePlane, kIORegistryIterateRecursively);
			IOService * root = IOService::getServiceRoot();
			unsigned busy = 0;

			printf("iokit_busy: the registry root is %s (busy %u)\n", root && root->getBusyState() ? "BUSY" : "quiet",
			    root ? root->getBusyState() : 0);
			while (iter != NULL) {
				OSObject * obj;
				while ((obj = iter->getNextObject()) != NULL) {
					IOService * service = OSDynamicCast(IOService, obj);
					if (service != NULL && service->getBusyState() != 0) {
						printf("iokit_busy: %s (class %s) busy %u, %s\n", service->getName(), service->getMetaClass()->getClassName(),
						    service->getBusyState(), service->isInactive() ? "inactive" : "active");
						busy++;
					}
				}
				if (iter->isValid()) {
					break;
				}
				iter->reset();
			}
			OSSafeReleaseNULL(iter);
			printf("iokit_busy: %u busy services\n", busy);
		}, NULL);
		clock_interval_to_deadline(busy_after, NSEC_PER_SEC, &deadline);
		thread_call_enter_delayed(busy_call, deadline);
	}

	/* Stand-ins for the closed graphics drivers that the Darwin window server talks to. */
	MiniIOSurfaceStart(this);
	MiniIOMobileFramebufferStart(this);
	MiniAppleKeyStoreStart();
	MiniIONetworkStackStart();
	MiniFairPlayStart();
	hakios_fairplay_crypter_start();
	MiniIOHIDResourceStart();
	MiniIOReportStart();
	return true;
}

/*
 * The time of day. There is no driver for a real-time clock here; whoever started the kernel
 * says what time it was then -- the boot-arg epoch= (seconds since 1970, put there by the
 * host scripts) or, failing that, the property boot-epoch of /chosen (the loader, from the
 * firmware's clock) -- and the kernel's own timer counts from there. Without either, or with
 * one earlier than this kernel was built, the calendar starts at the build (build_date.h):
 * a time we know to have passed, where 1970 has every daemon catch up on fifty-six years once
 * the network says the date. Process 1 may raise it further from what the volumes last wrote.
 *
 * The count is the generic timer's own (ml_get_hwclock(), CNTVCT), which runs on while the system sleeps, not
 * mach_absolute_time(), which the sleep holds still (psci_idle.c): clock_wakeup_calendar() counts the sleep from this
 * clock, and on the absolute time every sleep was one of no length -- the calendar fell behind by each, and powerd sent
 * an alarm already rung over and over (run-20261127-063920).
 */
static long gBootEpoch;         /* the calendar time at which the system timer read zero */

extern "C" uint64_t ml_get_hwclock(void);       /* osfmk/arm64: CNTVCT (machine_routines.h keeps it private) */

/* The generic timer's count since it started, which a sleep does not stop. */
static void
hwUptime(clock_sec_t * secs, clock_nsec_t * nsecs)
{
	uint64_t ns = 0;

	absolutetime_to_nanoseconds(ml_get_hwclock(), &ns);
	*secs = (clock_sec_t) (ns / NSEC_PER_SEC);
	*nsecs = (clock_nsec_t) (ns % NSEC_PER_SEC);
}

/* The same in whole seconds (syssleep=2's wakes). */
static long
hwSeconds(void)
{
	clock_sec_t secs;
	clock_nsec_t nsecs;

	hwUptime(&secs, &nsecs);
	return (long) secs;
}
static bool gBootEpochKnown;

static void
findBootEpoch(void)
{
	uint64_t epoch = 0;
	long earliest;
	const char * from = "epoch=";
	clock_sec_t secs;
	clock_nsec_t nsecs;

	if (gBootEpochKnown) {
		return;
	}
	gBootEpochKnown = true;
	earliest = build_date_floor(version);
	if (!PE_parse_boot_argn("epoch", &epoch, sizeof(epoch)) || epoch == 0) {
		IORegistryEntry * chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
		OSData * data = chosen ? OSDynamicCast(OSData, chosen->getProperty("boot-epoch")) : NULL;

		from = "the loader's boot-epoch";
		if (data != NULL && data->getLength() == sizeof(epoch)) {
			memcpy(&epoch, data->getBytesNoCopy(), sizeof(epoch));
		}
		OSSafeReleaseNULL(chosen);
	}
	hwUptime(&secs, &nsecs);
	if (epoch < (uint64_t) earliest) {
		if (epoch == 0) {
			printf("GenericARMPE: no time given: the calendar starts at %ld, this kernel's build\n", earliest);
		} else {
			printf("GenericARMPE: %s (%llu) is before this kernel's build: the calendar starts at %ld instead\n", from,
			    (unsigned long long) epoch, earliest);
		}
		epoch = (uint64_t) earliest;
	}
	gBootEpoch = (long) epoch - (long) secs;
}

long
GenericARMPE::getGMTTimeOfDay(void)
{
	clock_sec_t secs;
	clock_nsec_t nsecs;

	getUTCTimeOfDay(&secs, &nsecs);
	return (long) secs;
}

void
GenericARMPE::setGMTTimeOfDay(long secs)
{
	setUTCTimeOfDay((clock_sec_t) secs, 0);
}

/* (what PEGetUTCTimeOfDay() asks, clock_wakeup_calendar() among others: to the nanosecond) */
void
GenericARMPE::getUTCTimeOfDay(clock_sec_t * secs, clock_nsec_t * nsecs)
{
	clock_sec_t up;
	clock_nsec_t upns;

	findBootEpoch();
	if (gBootEpoch == 0) {
		*secs = 0;
		*nsecs = 0;
		return;
	}
	hwUptime(&up, &upns);
	*secs = (clock_sec_t) gBootEpoch + up;
	*nsecs = upns;
}

void
GenericARMPE::setUTCTimeOfDay(clock_sec_t secs, __unused clock_nsec_t nsecs)
{
	clock_sec_t up;
	clock_nsec_t upns;

	hwUptime(&up, &upns);
	gBootEpoch = (long) secs - (long) up;
	gBootEpochKnown = true;
}

/*
 * Alarms (COMMON-PORT.md "System sleep", step 3): the wakes powerd schedules (IOPMSchedulePowerEvent, its own
 * maintenance and sleep-service wakes) reach the root domain as PM settings, for a controller to set the RTC's alarm
 * with (a Mac's AppleRTC). Here the sleep's own wait keeps the time: the boot processor's timer, which runs on in
 * llcc-off, ends the wait at the earliest alarm still to come: a dark wake (sleepKernel()). powerd hands the next one
 * over as the system goes to sleep. Each is a calendar date in UTC (IOPMCalendarStruct, year 0: none) but the relative
 * one, seconds from the sleep's start. An alarm that has fired is forgotten; powerd sets the next.
 */
enum { kAlarmCalendar, kAlarmMaintenance, kAlarmSleepService, kAlarmKinds };
static const char * const gAlarmKeys[kAlarmKinds] = {
	kIOPMSettingAutoWakeCalendarKey, kIOPMSettingMaintenanceWakeCalendarKey, kIOPMSettingSleepServiceWakeCalendarKey
};
static IOLock * gAlarmLock;
static uint64_t gAlarmUTC[kAlarmKinds];         /* seconds since 1970; 0: none */
static uint32_t gAlarmRelative;                 /* WakeRelativeToSleep: seconds; 0: none */
static uint32_t gAlarmSets, gAlarmFired[kAlarmKinds + 1];
#define ALARM_RING 6
static struct { uint64_t due, woke; } gAlarmRing[ALARM_RING];  /* the last that rang: when due, when it woke (UTC s) */
static uint32_t gAlarmRingN;
static OSObject * gAlarmHandle;

/* (IOPMrootDomain's IOPMConvertCalendarToSeconds() is its own: days from 1970-01-01, the proleptic Gregorian way) */
static uint64_t
alarmSeconds(const IOPMCalendarStruct * c)
{
	int64_t y = (int64_t) c->year - (c->month <= 2);
	int64_t era = (y >= 0 ? y : y - 399) / 400;
	int64_t yoe = y - era * 400;
	int64_t doy = (153 * (c->month + (c->month > 2 ? -3 : 9)) + 2) / 5 + c->day - 1;
	int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	int64_t days = era * 146097 + doe - 719468;

	return days < 0 ? 0 : (uint64_t) days * 86400 + c->hour * 3600u + c->minute * 60u + c->second;
}

static IOReturn
alarmSetting(__unused OSObject * target, const OSSymbol * type, OSObject * value, __unused uintptr_t refcon)
{
	char line[160];

	IOLockLock(gAlarmLock);
	gAlarmSets++;
	if (type->isEqualTo(kIOPMSettingDebugWakeRelativeKey)) {
		OSNumber * n = OSDynamicCast(OSNumber, value);
		gAlarmRelative = n != NULL ? n->unsigned32BitValue() : 0;
		snprintf(line, sizeof(line), "sleep: alarm %s: %u s after the sleep's start\n", type->getCStringNoCopy(),
		    gAlarmRelative);
	} else {
		for (int k = 0; k < kAlarmKinds; k++) {
			if (!type->isEqualTo(gAlarmKeys[k])) {
				continue;
			}
			OSData * d = OSDynamicCast(OSData, value);
			const IOPMCalendarStruct * c = (d != NULL && d->getLength() == sizeof(IOPMCalendarStruct)) ?
			    (const IOPMCalendarStruct *) d->getBytesNoCopy() : NULL;
			gAlarmUTC[k] = (c != NULL && c->year != 0) ? alarmSeconds(c) : 0;
			if (c != NULL && c->year != 0) {
				snprintf(line, sizeof(line), "sleep: alarm %s: %04u-%02u-%02u %02u:%02u:%02u UTC\n",
				    type->getCStringNoCopy(), c->year, c->month, c->day, c->hour, c->minute, c->second);
			} else {
				snprintf(line, sizeof(line), "sleep: alarm %s: none\n", type->getCStringNoCopy());
			}
		}
	}
	IOLockUnlock(gAlarmLock);
	loader_log_line(line);
	return kIOReturnSuccess;
}

static IONotifier * gSleepWakeHeard;  /* (a dark wake's parts, below) */
static IOReturn sleepWakeHeard(void *, void *, UInt32, IOService *, void *, vm_size_t);

static void
alarmsRegister(IOService * pe)
{
	IOPMrootDomain * root = IOService::getPMRootDomain();
	const OSSymbol * keys[kAlarmKinds + 2];
	IOReturn r;

	if (gAlarmLock == NULL) {
		gAlarmLock = IOLockAlloc();
	}
	if (root == NULL) {
		IOLog("GenericARMPE: no root domain yet: powerd's alarms do not reach the sleep\n");
		return;
	}
	for (int k = 0; k < kAlarmKinds; k++) {
		keys[k] = OSSymbol::withCString(gAlarmKeys[k]);
	}
	keys[kAlarmKinds] = OSSymbol::withCString(kIOPMSettingDebugWakeRelativeKey);
	keys[kAlarmKinds + 1] = NULL;
	r = root->registerPMSettingController(keys, alarmSetting, pe, 0, &gAlarmHandle);
	for (int k = 0; k <= kAlarmKinds; k++) {
		keys[k]->release();
	}
	IOLog("GenericARMPE: powerd's alarms end the sleep (the wait's timer): 0x%x\n", r);
	if (gSleepWakeHeard == NULL) {
		gSleepWakeHeard = registerSleepWakeInterest(sleepWakeHeard, NULL, NULL);
	}
}

/*
 * The alarm that ends a sleep starting now: seconds to wait (0: none) and which (kAlarmKinds: the relative one).
 * Calendar alarms already past are left out.
 */
static uint32_t
alarmNext(int * kind)
{
	clock_sec_t now;
	clock_usec_t us;
	uint64_t best = 0;

	*kind = -1;
	if (gAlarmLock == NULL) {
		return 0;
	}
	clock_get_calendar_microtime(&now, &us);
	IOLockLock(gAlarmLock);
	for (int k = 0; k < kAlarmKinds; k++) {
		if (gAlarmUTC[k] > (uint64_t) now && (best == 0 || gAlarmUTC[k] - now < best)) {
			best = gAlarmUTC[k] - now;
			*kind = k;
		}
	}
	if (gAlarmRelative != 0 && (best == 0 || gAlarmRelative < best)) {
		best = gAlarmRelative;
		*kind = kAlarmKinds;
	}
	IOLockUnlock(gAlarmLock);
	return best > 3600 * 24 * 365 ? 3600 * 24 * 365 : (uint32_t) best;
}

/* An alarm that ended the sleep: forgotten (one shot), counted. */
static void
alarmFired(int kind)
{
	clock_sec_t up, now;
	clock_nsec_t upns;

	/*
	 * (the platform's clock, the generic timer's: the calendar takes the sleep in only later, at the root domain's
	 * clock_wakeup_calendar(), and read here it was a whole sleep behind -- run-20261127-065451: "late -143 s")
	 */
	hwUptime(&up, &upns);
	now = (clock_sec_t) gBootEpoch + up;
	IOLockLock(gAlarmLock);
	if (kind >= 0 && kind < kAlarmKinds) {
		gAlarmRing[gAlarmRingN % ALARM_RING].due = gAlarmUTC[kind];
		gAlarmRing[gAlarmRingN % ALARM_RING].woke = now;
		gAlarmRingN++;
	}
	if (kind == kAlarmKinds) {
		gAlarmRelative = 0;
	} else if (kind >= 0) {
		gAlarmUTC[kind] = 0;
	}
	if (kind >= 0) {
		gAlarmFired[kind]++;
	}
	IOLockUnlock(gAlarmLock);
}

static int
alarmsSysctl(__unused struct sysctl_oid * oidp, __unused void * arg1, __unused int arg2, struct sysctl_req * req)
{
	char text[700];
	clock_sec_t now;
	clock_usec_t us;
	size_t at;

	if (gAlarmLock == NULL) {
		return SYSCTL_OUT(req, "not started", sizeof("not started"));
	}
	clock_get_calendar_microtime(&now, &us);
	IOLockLock(gAlarmLock);
	at = (size_t) snprintf(text, sizeof(text), "now %lu; registered %s; settings %u; in s from now (0 none): calendar %lld, maintenance %lld, "
	    "sleep service %lld; relative %u s; fired: calendar %u, maintenance %u, sleep service %u, relative %u",
	    (unsigned long) now, gAlarmHandle != NULL ? "yes" : "NO", gAlarmSets,
	    gAlarmUTC[0] ? (long long) gAlarmUTC[0] - (long long) now : 0LL,
	    gAlarmUTC[1] ? (long long) gAlarmUTC[1] - (long long) now : 0LL,
	    gAlarmUTC[2] ? (long long) gAlarmUTC[2] - (long long) now : 0LL, gAlarmRelative,
	    gAlarmFired[0], gAlarmFired[1], gAlarmFired[2], gAlarmFired[3]);
	/* (the last that rang, oldest first: due@woke, in UTC seconds) */
	uint32_t first = gAlarmRingN > ALARM_RING ? gAlarmRingN - ALARM_RING : 0;
	for (uint32_t i = first; i < gAlarmRingN && at < sizeof(text); i++) {
		at += (size_t) snprintf(text + at, sizeof(text) - at, "%s%llu@%llu", i == first ? "; rang " : " ",
		    (unsigned long long) gAlarmRing[i % ALARM_RING].due,
		    (unsigned long long) gAlarmRing[i % ALARM_RING].woke);
	}
	IOLockUnlock(gAlarmLock);
	return SYSCTL_OUT(req, text, strlen(text) + 1);
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, sleep_alarms, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    alarmsSysctl, "A", "powerd's scheduled wakes as the sleep sees them");

/*
 * System sleep (COMMON-PORT.md "System sleep", step 1): what the root domain calls once every driver is asleep, in place
 * of IOCPUSleepKernel() -- whose boot processor is to come back through a warm reset this port has not got (with more
 * than one processor it waited for good). Suspend to idle: psci_idle.c's hakios_sleep_wait() keeps the boot processor
 * in WFI, the others off, until a wake source (the power key) or the end of a test sleep. The time and the clocks go on
 * meanwhile (the generic timer does not stop), so the calendar needs nothing at the wake. Boot-arg syssleep=0 refuses
 * system sleep (0003-iokit.patch).
 *
 * kern.hakios.sleep_test=S (root): the system to sleep now, the test's timer to wake it after S seconds (1 to 3600).
 * kern.hakios.sleeps: the counts.
 */
static uint32_t gSleepTestSeconds;
static struct {
	uint32_t sleeps, refused, by_timer, by_interrupt, last_by, pets;
	uint64_t asleep_ns, last_ns;
	int last_error;
	/* the last sleep: the radio at its start (2: dozing; 0, 1: not in time; -3: not asked, no network joined; -1: no doze
	 * thread; -2: no Wi-Fi), the AOP's records' growth
	 * over it (aosd, cxsd, DDR's low-power modes: counts and ms; known: the records were readable) */
	int wifi_doze;
	uint32_t wifi_dozed;
	bool records_known;
	uint32_t record_n[3];
	uint64_t record_ms[3];
	uint32_t test_asks;             /* kern.hakios.sleep_test writes the root domain took */
	int gpu;                        /* the GPU at the last sleep's start: 1 in slumber, 0 awake, -1 none */
	uint32_t dark;                  /* wakes left dark (not the key's nor the test's: the display stays off) */
	uint32_t by_ipcc;               /* of those, by the IPCC doorbells' interrupt: the audio DSP's, the modem's or the AOP's */
	uint32_t by_alarm;              /* wakes at an alarm's time (powerd's scheduled wakes) */
	uint32_t by_usb;                /* of those, by USB's event interrupt (the host's traffic, on the cable) */
	uint32_t charger_lit;           /* a charger plugged in that lit the display (hakios_charger_arrived()) */
	char set_line[420];             /* what the llcc-off asks found while it slept (soc_sleep.c) */
	char cx_line[300];              /* the last sleep without CX collapse: who held CX (the AOP's monitor, soc_sleep.c) */
	uint32_t wifi_retries;          /* sleeps cut short for the radio, awake at their start (kern.hakios.sleep_wifi_retry) */
	uint32_t key_calls;             /* sleeps called off by the power key while they were prepared */
	uint32_t settle_n, settle_late, settle_ms;     /* PCIe0's clocks stopped before a sleep (in ms in all), or not in time */
	uint32_t rx_waits;              /* sleeps cut to a second by a frame for us just before (kern.hakios.sleep_rx_wake_ms) */
	uint32_t rx_holds;              /* the "hakios wifi rx" CPU assertion taken (rxHold()) */
	uint32_t modem_n;               /* the modem's own sleeps during ours, and their time (mpss.c: its SMEM record 605) */
	uint64_t modem_ms;
	bool lpis_kept;                 /* the last sleep left the radio's MSIs (LPIs) unmasked: a wake source */
	int ufs, ufs_why;               /* UFS's domain at the last sleep's start: 1 off, 0 on (why: 1 busy, 2 not in Hibern8,
	                                 * 3 power-down off), -1 none */
	int sound;                      /* the speakers' stream at the last sleep's start: 1 stopped, 0 RUNNING, -1 none */
	/* how long a dark wake kept the system up: from its end of sleepKernel() to the next sleepKernel() (what powerd and
	 * the work it waits for took), in all and by bucket (up to 1, 2, 3, 5, 10, 30 s, longer) */
	uint32_t awake_n, awake_in[7];
	uint64_t awake_ms;
} gSleeps;
static uint64_t gDarkWokeAt;            /* mach_absolute_time() at the last dark wake's end of sleepKernel(); 0: not dark */
/*
 * A dark wake's parts, from the root domain's messages (heard as a kernel sleep/wake client that answers at once):
 * from the end of sleepKernel() to kIOMessageSystemHasPoweredOn, from there to the first kIOMessageCanSystemSleep (the
 * idle timer: kMinimumTimeBeforeIdleSleep, 3 s after the processor's wake on iOS), from there to
 * kIOMessageSystemWillSleep (the clients' answers), and from there to sleepKernel() (the drivers going down). Then, in
 * sleepKernel() itself, the time before the wait (the radio's doze, PCIe, UFS, the records) in every sleep, and after
 * the wait up to the dark wake's end of it. In kern.hakios.sleeps.
 */
static struct {
	uint32_t n, prep_n;
	uint64_t on_ms, can_ms, will_ms, down_ms, prep_ms, resume_ms;
} gWakeParts;
static uint64_t gPartOn, gPartCan, gPartWill, gWaitEndAt;

static uint64_t
absMs(uint64_t abs)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(abs, &ns);
	return ns / NSEC_PER_MSEC;
}

static IOReturn
sleepWakeHeard(void * target __unused, void * refCon __unused, UInt32 messageType, IOService * provider __unused,
    void * messageArgument __unused, vm_size_t argSize __unused)
{
	uint64_t now = mach_absolute_time();

	if (gDarkWokeAt == 0) {
		return kIOReturnSuccess;
	}
	if (messageType == kIOMessageSystemHasPoweredOn && gPartOn == 0) {
		gPartOn = now;
	} else if (messageType == kIOMessageCanSystemSleep && gPartCan == 0) {
		gPartCan = now;
	} else if (messageType == kIOMessageSystemWillSleep) {
		gPartWill = now;
	}
	return kIOReturnSuccess;       /* (and no time asked for: answered) */
}
/* kern.hakios.sleep_lpis: 1 (default) a dozing radio's MSIs wake the system; 0 masked while it sleeps (as step 1) */
static uint32_t gSleepLpis = 1;
SYSCTL_UINT(_kern_hakios, OID_AUTO, sleep_lpis, CTLFLAG_RW | CTLFLAG_LOCKED, &gSleepLpis, 0,
    "1: a dozing radio's MSIs (LPIs) wake the sleeping system (Wi-Fi reaches it); 0: masked while it sleeps");
/*
 * kern.hakios.sleep_wifi_retry: a sleep that begins with the radio joined but not dozing (its firmware said not now
 * until the wait for it ran out) wakes after this many seconds, dark, so that the next sleep begins with it dozing. Such
 * a sleep holds CX up (PCIe's bus vote) and Wi-Fi cannot wake it (the radio's MSIs masked: an awake radio's would wake it
 * for every frame); power round 1: one lasted 141 s, deaf, until the cable came back. The same for one whose Wi-Fi link
 * was not settled in time (hakios_soc_pcie0_settle(): the radio woke again in the wait), which could stay without SoC sleep
 * to its end. 0: no retry.
 */
static uint32_t gSleepWifiRetry = 10;
/*
 * kern.hakios.sleep_held_spans: a sleep in which the SoC has not gone down for that many of its 5 s spans in a row
 * (soc_sleep.c: hakios_soc_sleep_span()) ends, dark, and the next begins with the Wi-Fi link handed over anew, which is what
 * frees it. A dark wake takes some 4 s: one that comes back within a minute doubles the spans, up to 10 minutes' worth, for
 * something that a new sleep does not cure. 0: never ended.
 */
static uint32_t gSleepHeldSpans = 2, gSleepHeldNow, gSleepHeldEnds;
enum { kSleepHeldMost = 120, kSleepHeldWell = 12, kSleepByHeld = 1023 };      /* (psci_idle.c: SLEEP_BY_HELD) */
SYSCTL_UINT(_kern_hakios, OID_AUTO, sleep_held_spans, CTLFLAG_RW | CTLFLAG_LOCKED, &gSleepHeldSpans, 0,
    "spans of 5 s without SoC sleep in a row that end a system sleep, for a new one; 0: never");
SYSCTL_UINT(_kern_hakios, OID_AUTO, sleep_pet_seconds, CTLFLAG_RW | CTLFLAG_LOCKED, &hakios_sleep_pet_seconds, 0,
    "seconds between the watchdog's pets while the system sleeps, the spans of sleep_held_spans too (1-10; the default 5)");
SYSCTL_UINT(_kern_hakios, OID_AUTO, sleep_held_ends, CTLFLAG_RD | CTLFLAG_LOCKED, &gSleepHeldEnds, 0,
    "system sleeps ended for that");
/* kern.hakios.sleep_pcie_settle_ms: how long a sleep waits for PCIe0's clocks to stop once the radio dozes, and _age_ms: how
 * long the audio DSP must have had the link before a sleep begins (soc_sleep.c: hakios_soc_pcie0_settle()) */
static uint32_t gSleepPcieSettleMs = 1000, gSleepPcieAgeMs = 1000;
SYSCTL_UINT(_kern_hakios, OID_AUTO, sleep_pcie_age_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &gSleepPcieAgeMs, 0,
    "ms the audio DSP must have had the Wi-Fi link before a sleep begins (the radio wants it once more on its way to sleep)");
SYSCTL_UINT(_kern_hakios, OID_AUTO, sleep_pcie_settle_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &gSleepPcieSettleMs, 0,
    "ms a sleep waits for PCIe0's clocks to stop (the audio DSP done taking the Wi-Fi link down) before it begins; 0: none");
/*
 * A frame for us (not a group's) keeps the system awake sleep_rx_wake_ms after it: a CPU assertion of the root domain's
 * ("hakios wifi rx"), which refuses system sleep while on (IOPMrootDomain::checkSystemSleepAllowed: kPMCPUAssertion) and
 * keeps a dark wake from ending -- what iOS's own Wi-Fi driver holds for a packet that woke the system, and Android's
 * WLAN driver's rx wake lock. Its program (sweetd, a push) then runs, and holds its own while it works. Power round 7:
 * the second's sleep that came instead cost a request arriving in it 1..2 s. sleepKernel() keeps that second for a
 * frame that came after the sleep was decided.
 */
static IOPMDriverAssertionID gRxAssertion;
static uint64_t gRxUntil;               /* (mach_absolute_time) */
static uint32_t gRxArmed;
static bool gRxOn;
extern uint32_t gSleepRxWakeMs;

static bool
rxArm(void)
{
	uint32_t expected = 0;

	return __atomic_compare_exchange_n(&gRxArmed, &expected, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static void
rxHold(thread_call_param_t, thread_call_param_t)
{
	IOPMrootDomain * root = IOService::getPMRootDomain();
	uint64_t now = mach_absolute_time(), until = __atomic_load_n(&gRxUntil, __ATOMIC_RELAXED);

	if (root == NULL) {
		__atomic_store_n(&gRxArmed, 0, __ATOMIC_RELEASE);
		return;
	}
	if (now < until) {
		if (!gRxOn) {
			if (gRxAssertion == 0) {
				gRxAssertion = root->createPMAssertion(kIOPMDriverAssertionCPUBit, kIOPMDriverAssertionLevelOn,
				    root, "hakios wifi rx");
			} else {
				(void) root->setPMAssertionLevel(gRxAssertion, kIOPMDriverAssertionLevelOn);
			}
			gRxOn = gRxAssertion != 0;
			gSleeps.rx_holds++;
		}
		thread_call_enter_delayed(gRxCall, until);
		return;
	}
	if (gRxOn) {
		(void) root->setPMAssertionLevel(gRxAssertion, kIOPMDriverAssertionLevelOff);
		gRxOn = false;
	}
	__atomic_store_n(&gRxArmed, 0, __ATOMIC_RELEASE);
	if (__atomic_load_n(&gRxUntil, __ATOMIC_RELAXED) > mach_absolute_time() && rxArm()) {
		thread_call_enter(gRxCall);     /* (a frame between the look and the disarm) */
	}
}

void
hakios_wifi_rx_ours(void)
{
	uint64_t span;

	if (gSleepRxWakeMs == 0 || gRxCall == NULL) {
		return;
	}
	nanoseconds_to_absolutetime((uint64_t) gSleepRxWakeMs * NSEC_PER_MSEC, &span);
	__atomic_store_n(&gRxUntil, mach_absolute_time() + span, __ATOMIC_RELAXED);
	if (rxArm()) {
		thread_call_enter(gRxCall);
	}
}

/* kern.hakios.sleep_rx_wake_ms: a frame for us this recently makes a sleep last a second (Android's rx wake lock) */
uint32_t gSleepRxWakeMs = 1000;
SYSCTL_UINT(_kern_hakios, OID_AUTO, sleep_rx_wake_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &gSleepRxWakeMs, 0,
    "a frame for us (not a group's) this many ms before a sleep makes it last a second, then dark: its program runs; 0: off");
SYSCTL_UINT(_kern_hakios, OID_AUTO, sleep_wifi_retry, CTLFLAG_RW | CTLFLAG_LOCKED, &gSleepWifiRetry, 0,
    "seconds after which a sleep that began with the radio awake (joined, not dozing) wakes, dark, to sleep again with it dozing; 0: none");

static int
sleepTestSysctl(__unused struct sysctl_oid * oidp, __unused void * arg1, __unused int arg2, struct sysctl_req * req)
{
	int value = 0, error = sysctl_handle_int(oidp, &value, 0, req);
	IOPMrootDomain * root = IOService::getPMRootDomain();
	IOReturn result;

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (value < 1 || value > 3600) {
		return EINVAL;
	}
	if (root == NULL) {
		return ENODEV;
	}
	gSleepTestSeconds = (uint32_t) value;
	result = root->sleepSystemOptions(NULL);
	if (result != kIOReturnSuccess) {
		gSleepTestSeconds = 0;
		return result == kIOReturnNotPermitted ? EPERM : EIO;
	}
	gSleeps.test_asks++;
	return 0;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, sleep_test, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0,
    sleepTestSysctl, "I", "test: the system sleeps now and its timer wakes it after this many seconds (not with syssleep=0)");

static int
sleepsSysctl(__unused struct sysctl_oid * oidp, __unused void * arg1, __unused int arg2, struct sysctl_req * req)
{
	char text[2600];
	size_t at;

	at = (size_t) snprintf(text, sizeof(text), "sleeps %u (refused %u, last error %d); woken by the test's timer %u, by an "
	    "interrupt %u (last: %u, after %llu ms); asleep %llu ms in all; watchdog fed %u times; ", gSleeps.sleeps,
	    gSleeps.refused, gSleeps.last_error, gSleeps.by_timer, gSleeps.by_interrupt, gSleeps.last_by,
	    gSleeps.last_ns / NSEC_PER_MSEC, gSleeps.asleep_ns / NSEC_PER_MSEC, gSleeps.pets);
	if (at < sizeof(text)) {
		at += hakios_sleep_deep_text(text + at, sizeof(text) - at);
	}
	if (at < sizeof(text)) {
		if (gSleeps.records_known) {
			at += (size_t) snprintf(text + at, sizeof(text) - at, "; last sleep: aosd +%u (+%llu ms), cxsd +%u "
			    "(+%llu ms), ddr lpm +%u (+%llu ms)", gSleeps.record_n[0], gSleeps.record_ms[0], gSleeps.record_n[1],
			    gSleeps.record_ms[1], gSleeps.record_n[2], gSleeps.record_ms[2]);
		} else {
			at += (size_t) snprintf(text + at, sizeof(text) - at, "; last sleep: the AOP's records not read");
		}
	}
	if (at < sizeof(text)) {
		(void) snprintf(text + at, sizeof(text) - at, "; Wi-Fi at the last sleep's start: %s (dozed for %u sleeps); "
		    "GPU %s; UFS %s; sound %s; %s; test sleeps asked %u; dark wakes %u (by a doorbell of the DSP, the modem or the AOP %u, by USB %u); alarms %u; a charger lit it %u; LPIs %s", gSleeps.wifi_doze == 2 ? "dozing" : gSleeps.wifi_doze == -2 ? "none" :
		    gSleeps.wifi_doze == -1 ? "no doze thread" : gSleeps.wifi_doze == -3 ? "not joined" : "awake", gSleeps.wifi_dozed,
		    gSleeps.gpu == 1 ? "in slumber" : gSleeps.gpu == 0 ? "AWAKE" : "none",
		    gSleeps.ufs == 1 ? "off" : gSleeps.ufs == -1 ? "none" : gSleeps.ufs_why == 1 ? "ON (busy)" :
		    gSleeps.ufs_why == 2 ? "ON (not in Hibern8)" : "ON (power-down off)",
		    gSleeps.sound == 1 ? "stopped" : gSleeps.sound == 0 ? "RUNNING" : "none",
		    gSleeps.set_line[0] ? gSleeps.set_line : "sleep set: not read", gSleeps.test_asks, gSleeps.dark,
		    gSleeps.by_ipcc, gSleeps.by_usb, gSleeps.by_alarm, gSleeps.charger_lit, gSleeps.lpis_kept ? "live" : "masked");
	}
	at = strlen(text);
	if (at < sizeof(text)) {
		(void) snprintf(text + at, sizeof(text) - at, "; awake after a dark wake: %u times, %llu ms in all (up to 1 s %u, "
		    "2 s %u, 3 s %u, 5 s %u, 10 s %u, 30 s %u, longer %u)", gSleeps.awake_n, gSleeps.awake_ms, gSleeps.awake_in[0],
		    gSleeps.awake_in[1], gSleeps.awake_in[2], gSleeps.awake_in[3], gSleeps.awake_in[4], gSleeps.awake_in[5],
		    gSleeps.awake_in[6]);
	}
	at = strlen(text);
	if (at < sizeof(text)) {
		(void) snprintf(text + at, sizeof(text) - at, "; its parts in %u: to powered on %llu ms, to can-sleep %llu, "
		    "to will-sleep %llu, to the sleep %llu; in the sleep: before the wait %llu ms in %u sleeps, after it %llu",
		    gWakeParts.n, gWakeParts.on_ms, gWakeParts.can_ms, gWakeParts.will_ms, gWakeParts.down_ms, gWakeParts.prep_ms,
		    gWakeParts.prep_n, gWakeParts.resume_ms);
	}
	at = strlen(text);
	if (at < sizeof(text)) {
		(void) snprintf(text + at, sizeof(text) - at, "; cut short for Wi-Fi %u; a second for a frame for us %u; called off by the power key %u; PCIe0 "
		    "settled before %u sleeps (%u ms in all), not in time %u; kept awake for a frame for us %u times; the modem asleep %llu ms of ours (%u times); the last "
		    "sleep without CX collapse: %s", gSleeps.wifi_retries, gSleeps.rx_waits, gSleeps.key_calls, gSleeps.settle_n, gSleeps.settle_ms,
		    gSleeps.settle_late, gSleeps.rx_holds, gSleeps.modem_ms, gSleeps.modem_n, gSleeps.cx_line[0] ? gSleeps.cx_line : "none yet");
	}
	return SYSCTL_OUT(req, text, strlen(text) + 1);
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, sleeps, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    sleepsSysctl, "A", "system sleeps: how many, what woke them, how long");

/* soc_sleep.c's sleep-set line ("asks +N armed +N ..."): armed at least once in that sleep */
static bool
setArmed(const char * text)
{
	static const char key[] = " armed +";

	for (; *text != 0; text++) {
		size_t k = 0;

		while (key[k] != 0 && text[k] == key[k]) {
			k++;
		}
		if (key[k] == 0) {
			return text[k] >= '1' && text[k] <= '9';
		}
	}
	return false;
}

/*
 * What calls off a sleep that is still being prepared (sleepKernel()), threads running but the radio's sends held: a frame
 * for us, whose program answers only when the radio is let go, and a press of the power key, whose interrupt is past by the
 * time the system sleeps and so would not wake it.
 */
static uint32_t gSleepPresses;
static bool
sleepKeyPressed(void)
{
	return hakios_buttons_power_presses != NULL && hakios_buttons_power_presses() != gSleepPresses;
}

static bool
sleepCalledOff(void)
{
	return sleepKeyPressed() || (gSleepRxWakeMs != 0 && lx_rx_ours_ms != NULL && lx_rx_ours_ms() < gSleepRxWakeMs);
}

void
GenericARMPE::sleepKernel(void)
{
	IOPMrootDomain * root = getPMRootDomain();
	uint32_t seconds = gSleepTestSeconds, by = 0, pets = 0;
	uint64_t ns = 0;
	char line[440];
	int error;

	uint32_t n0[3] = { 0 }, n1[3] = { 0 }, modemN0 = 0, modemN1 = 0;
	uint64_t modemT0 = 0, modemT1 = 0;
	bool modemAsleep0 = false, modemAsleep1 = false, modemKnown = false;
	char subsysLine[300], ddrLine[300];
	uint64_t ms0[3] = { 0 }, ms1[3] = { 0 };
	bool known, test = gSleepTestSeconds != 0, wifiRetry = false;
	int settle = -2;
	unsigned rxMs = ~0u;
	int alarm = -1;                 /* the alarm whose time ends this sleep (alarmNext()); -1: none */

	if (gSleepMode == 2) {
		/* Apple's way: every processor through quiesceCPU(), the boot one last, until a wake (scheduledWake()) */
		gSleepTestSeconds = 0;
		gSleepingDeep = true;
		super::sleepKernel();           /* (IOCPUSleepKernel()) */
		gSleepingDeep = false;
		return;
	}
	uint64_t enteredAt = mach_absolute_time();

	gSleepPresses = hakios_buttons_power_presses != NULL ? hakios_buttons_power_presses() : 0;
	gSleepTestSeconds = 0;
	if (gDarkWokeAt != 0) {
		static const uint32_t upTo[6] = { 1000, 2000, 3000, 5000, 10000, 30000 };
		uint64_t awakeNs, now = mach_absolute_time();
		uint32_t awakeMs, b = 0;

		if (gPartOn >= gDarkWokeAt && gPartCan >= gPartOn && gPartWill >= gPartCan && now >= gPartWill) {
			gWakeParts.n++;
			gWakeParts.on_ms += absMs(gPartOn - gDarkWokeAt);
			gWakeParts.can_ms += absMs(gPartCan - gPartOn);
			gWakeParts.will_ms += absMs(gPartWill - gPartCan);
			gWakeParts.down_ms += absMs(now - gPartWill);
		}
		if (gWaitEndAt != 0 && gDarkWokeAt >= gWaitEndAt) {
			gWakeParts.resume_ms += absMs(gDarkWokeAt - gWaitEndAt);
		}

		absolutetime_to_nanoseconds(mach_absolute_time() - gDarkWokeAt, &awakeNs);
		awakeMs = awakeNs / NSEC_PER_MSEC > UINT32_MAX ? UINT32_MAX : (uint32_t) (awakeNs / NSEC_PER_MSEC);
		while (b < 6 && awakeMs > upTo[b]) {
			b++;
		}
		gSleeps.awake_in[b]++;
		gSleeps.awake_n++;
		gSleeps.awake_ms += awakeMs;
		gDarkWokeAt = 0;
	}
	if (seconds == 0) {
		seconds = alarmNext(&alarm);
	}
	/*
	 * Step 2: the radio dozes first (threads still run), so that PCIe gives up its bus vote and CX can collapse while
	 * the system sleeps; frames sent meanwhile wait for the wake.
	 */
	gSleeps.sound = hakios_sound_sleep_prepare != NULL ? hakios_sound_sleep_prepare() : -1;
	gSleeps.gpu = hakios_gpu_sleep_now != NULL ? hakios_gpu_sleep_now() : -1;
	gSleeps.wifi_doze = lx_doze_for_sleep(5000);  /* (the firmware's not now takes ~1 s, then again 1 s later) */
	rxMs = lx_rx_ours_ms != NULL ? lx_rx_ours_ms() : ~0u;
	if (!test && gSleepRxWakeMs != 0 && rxMs < gSleepRxWakeMs) {
		lx_doze_sleep_over();
		gSleeps.rx_waits++;
		gSleeps.dark++;
		gPartOn = gPartCan = gPartWill = 0;
		snprintf(line, sizeof(line), "sleep: aborted for a frame for us %u ms before (at doze): a dark wake\n", rxMs);
		loader_log_line(line);
		if (root != NULL) {
			root->claimSystemWakeEvent(this, kIOPMWakeEventSource, "hakios wifi rx");
		}
		gDarkWokeAt = mach_absolute_time();
		return;
	}
	hakios_sleep_keep_lpis(gSleeps.wifi_doze == 2 && gSleepLpis != 0);  /* (a dozing radio calls by MSI: a wake source) */
	if (gSleeps.wifi_doze == 2) {
		gSleeps.wifi_dozed++;
		/* (the Wi-Fi link handed to the audio DSP: soc_sleep.c says what is waited for) */
		if (hakios_soc_pcie0_settle != NULL && gSleepPcieSettleMs != 0) {
			settle = hakios_soc_pcie0_settle(gSleepPcieSettleMs, gSleepPcieAgeMs, test ? NULL : sleepCalledOff);
			gSleeps.settle_n += settle >= 0;
			gSleeps.settle_late += settle == -1;
			gSleeps.settle_ms += settle > 0 ? (uint32_t) settle : 0;
		}
	}
	/* (storage last: the radio, the GPU and what ran in the wait may have written; its domain on keeps CX up the whole sleep) */
	gSleeps.ufs = hakios_ufs_sleep_prepare != NULL ? hakios_ufs_sleep_prepare(1500, &gSleeps.ufs_why) : -1;
	gSleeps.lpis_kept = gSleeps.wifi_doze == 2 && gSleepLpis != 0;
	if (!test && gSleepWifiRetry != 0 && (gSleeps.wifi_doze == 0 || gSleeps.wifi_doze == 1 || settle == -1) &&
	    (seconds == 0 || seconds > gSleepWifiRetry)) {
		/* (joined, awake or only just dozing: back soon, dark, to sleep again with it dozing; the alarm stays for the next sleep) */
		seconds = gSleepWifiRetry;
		alarm = -1;
		wifiRetry = true;
		gSleeps.wifi_retries++;
	}
	known = hakios_soc_sleep_records != NULL && hakios_soc_sleep_records(n0, ms0);
	if (hakios_soc_sleep_spans_begin != NULL) {
		if (gSleepHeldNow < gSleepHeldSpans || gSleepHeldSpans == 0) {
			gSleepHeldNow = gSleepHeldSpans;
		}
		hakios_soc_sleep_spans_begin(test || wifiRetry ? 0 : gSleepHeldNow);
	}
	if (hakios_soc_sleep_arc_delta != NULL) {
		(void) hakios_soc_sleep_arc_delta(true, NULL, 0);
	}
	if (hakios_soc_cx_watch != NULL) {
		(void) hakios_soc_cx_watch(true, NULL, 0);
	}
	modemKnown = hakios_mpss_sleep_stats != NULL && hakios_mpss_sleep_stats(&modemN0, &modemT0, &modemAsleep0);
	if (hakios_soc_subsys_sleep != NULL) {
		(void) hakios_soc_subsys_sleep(true, NULL, 0);
	}
	/*
	 * Last: a frame for us that reached the host a moment ago waits for a program that has not run yet (the radio took it
	 * while entering its doze, or while UFS/PCIe settled). Abort the sleep immediately instead of sleeping a second, wake
	 * the radio, and claim a dark wake so the program runs at once.
	 */
	rxMs = lx_rx_ours_ms != NULL ? lx_rx_ours_ms() : ~0u;
	if (!test && gSleepRxWakeMs != 0 && rxMs < gSleepRxWakeMs) {
		lx_doze_sleep_over();
		gSleeps.rx_waits++;
		gSleeps.dark++;
		gPartOn = gPartCan = gPartWill = 0;
		snprintf(line, sizeof(line), "sleep: aborted for a frame for us %u ms before: a dark wake\n", rxMs);
		loader_log_line(line);
		if (root != NULL) {
			root->claimSystemWakeEvent(this, kIOPMWakeEventSource, "hakios wifi rx");
		}
		gDarkWokeAt = mach_absolute_time();
		return;
	}
	if (!test && sleepKeyPressed()) {
		/* (the press itself went to the programs as any other; the system's part of a wake by the key, as below) */
		lx_doze_sleep_over();
		gPartOn = gPartCan = gPartWill = 0;
		gSleeps.key_calls++;
		loader_log_line("sleep: called off by the power key: the user's wake\n");
		if (root != NULL) {
			root->claimSystemWakeEvent(this, kIOPMWakeEventSource | kIOPMWakeEventUserPME, "hakios power key");
			root->requestUserActive(this, "power key wake");
		}
		return;
	}
	snprintf(line, sizeof(line), "sleep: the system sleeps%s%s; Wi-Fi %s; PCIe0 settled %s%d ms\n",
	    alarm >= 0 ? " until an alarm: " :
	    wifiRetry ? " for a while: Wi-Fi not at rest, again when it is" : seconds != 0 ? " (a test: its timer wakes it)" : "",
	    alarm < 0 ? "" : alarm == kAlarmKinds ? kIOPMSettingDebugWakeRelativeKey : gAlarmKeys[alarm],
	    gSleeps.wifi_doze == 2 ? "dozing" : gSleeps.wifi_doze == -3 ? "not joined" : "not dozing",
	    settle == -1 ? "NOT in " : settle == -2 ? "(nothing to wait for) " : "in ",
	    settle == -1 ? (int) (gSleepPcieSettleMs + gSleepPcieAgeMs) : settle < 0 ? 0 : settle);
	loader_log_line(line);
	IOPlatformActionsPreSleep();
	if (root != NULL) {
		root->stop_watchdog_timer();    /* (the sleep/wake watchdog: as IOCPUSleepKernel() does around the sleep) */
	}
	gWakeParts.prep_n++;
	gWakeParts.prep_ms += absMs(mach_absolute_time() - enteredAt);
	if (hakios_adsp_note_sleep != NULL) {
		hakios_adsp_note_sleep();
	}
	if (hakios_mpss_note_sleep != NULL) {
		hakios_mpss_note_sleep();
	}
	if (hakios_slpi_awake != NULL) {
		hakios_slpi_awake(false);
	}
	if (hakios_llcc_sleep != NULL) {
		hakios_llcc_sleep(true);
	}
	error = hakios_sleep_wait(seconds, &by, &ns, &pets);
	if (hakios_llcc_sleep != NULL) {
		hakios_llcc_sleep(false);
	}
	if (hakios_slpi_awake != NULL) {
		hakios_slpi_awake(true);
	}
	gWaitEndAt = mach_absolute_time();
	if (hakios_adsp_note_wake != NULL) {
		hakios_adsp_note_wake(hakios_adsp_wake_intid != NULL && by == hakios_adsp_wake_intid());
	}
	gPartOn = gPartCan = gPartWill = 0;
	if (root != NULL) {
		root->start_watchdog_timer();
	}
	IOPlatformActionsPostResume();
	/*
	 * (read first: the modem's and the DSPs' own records, before our wake's traffic wakes them; and the DDR votes while the
	 * radio still dozes, the Wi-Fi link still the audio DSP's)
	 */
	modemKnown = modemKnown && hakios_mpss_sleep_stats(&modemN1, &modemT1, &modemAsleep1);
	subsysLine[0] = ddrLine[0] = 0;
	if (error == 0 && ns >= 5 * NSEC_PER_SEC) {
		if (hakios_soc_subsys_sleep != NULL) {
			(void) hakios_soc_subsys_sleep(false, subsysLine, sizeof(subsysLine));
		}
		if (hakios_soc_ddr_votes != NULL) {
			(void) hakios_soc_ddr_votes(ddrLine, sizeof(ddrLine));
		}
	}
	if (error == 0 && hakios_battmgr_woke != NULL) {
		hakios_battmgr_woke(ns / NSEC_PER_MSEC, gWaitEndAt);        /* (after the records: it wakes the audio DSP) */
	}
	if (error == 0 && lx_doze_slept != NULL) {
		lx_doze_slept(ns);
	}
	lx_doze_sleep_over();
	gSleeps.records_known = known && hakios_soc_sleep_records(n1, ms1);
	gSleeps.set_line[0] = 0;
	if (hakios_soc_sleep_arc_delta != NULL) {
		(void) hakios_soc_sleep_arc_delta(false, gSleeps.set_line, sizeof(gSleeps.set_line));
		snprintf(line, sizeof(line), "sleep: %.410s\n", gSleeps.set_line);
		loader_log_line(line);
	}
	for (int i = 0; i < 3; i++) {
		gSleeps.record_n[i] = n1[i] - n0[i];
		gSleeps.record_ms[i] = ms1[i] - ms0[i];
	}

	gSleeps.last_error = error;
	if (error != 0) {
		gSleeps.refused++;
		snprintf(line, sizeof(line), "sleep: NOT ASLEEP (%d: %s)\n", error,
		    error == ENODEV ? "nothing could wake it" : "the other processors did not go");
		loader_log_line(line);
		return;
	}
	gSleeps.sleeps++;
	gSleeps.last_by = by;
	gSleeps.last_ns = ns;
	gSleeps.asleep_ns += ns;
	gSleeps.pets += pets;
	if (by == 27) {
		gSleeps.by_timer++;
	} else {
		gSleeps.by_interrupt++;
	}
	snprintf(line, sizeof(line), "sleep: woken by %s %u after %llu ms (watchdog fed %u times)\n",
	    by == 27 ? "the test's timer, interrupt" : "interrupt", by, ns / NSEC_PER_MSEC, pets);
	loader_log_line(line);
	snprintf(line, sizeof(line), "sleep: aosd +%u (+%llu ms), cxsd +%u (+%llu ms), ddr lpm +%u (+%llu ms)%s\n",
	    gSleeps.record_n[0], gSleeps.record_ms[0], gSleeps.record_n[1], gSleeps.record_ms[1], gSleeps.record_n[2],
	    gSleeps.record_ms[2], gSleeps.records_known ? "" : " (not read)");
	loader_log_line(line);
	if (modemKnown) {
		/* (the counter's ticks: 19.2 MHz) */
		uint64_t modemMs = (modemT1 - modemT0) / 19200;

		gSleeps.modem_n += modemN1 - modemN0;
		gSleeps.modem_ms += modemMs;
		snprintf(line, sizeof(line), "sleep: the modem slept %llu of %llu ms (%u times; asleep at the start %u, at the end %u)\n",
		    modemMs, ns / NSEC_PER_MSEC, modemN1 - modemN0, modemAsleep0, modemAsleep1);
		loader_log_line(line);
	}
	if (subsysLine[0]) {
		snprintf(line, sizeof(line), "sleep: %.300s\n", subsysLine);
		loader_log_line(line);
	}
	if (ddrLine[0]) {
		snprintf(line, sizeof(line), "sleep: %.300s\n", ddrLine);
		loader_log_line(line);
	}
	/* (armed at least once, and still no CX collapse: someone else held it; on the cable USB holds it, by design) */
	if (gSleeps.records_known && gSleeps.record_n[1] == 0 && ns >= 5 * NSEC_PER_SEC && hakios_soc_cx_watch != NULL &&
	    setArmed(gSleeps.set_line)) {
		char cx[sizeof(gSleeps.cx_line)];

		if (hakios_soc_cx_watch(false, cx, sizeof(cx)) != 0) {
			strlcpy(gSleeps.cx_line, cx, sizeof(gSleeps.cx_line));
			snprintf(line, sizeof(line), "sleep: %.150s\n", cx);
			loader_log_line(line);
		}
	}
	if (hakios_sleep_deep_one != NULL && ns >= 5 * NSEC_PER_SEC) {
		char ours[300];

		if (hakios_sleep_deep_one(ours, sizeof(ours)) != 0) {
			snprintf(line, sizeof(line), "sleep: %.300s\n", ours);
			loader_log_line(line);
		}
	}
	if (hakios_soc_lpm_mon_raw != NULL && ns >= 5 * NSEC_PER_SEC) {
		char raw[400];

		if (hakios_soc_lpm_mon_raw(raw, sizeof(raw)) != 0) {
			snprintf(line, sizeof(line), "sleep: %.400s\n", raw);
			loader_log_line(line);
		}
	}
	if (root == NULL) {
		return;
	}
	if (hakios_soc_sleep_spans != NULL && ns >= 5 * NSEC_PER_SEC) {
		char spans[160];
		uint32_t well = hakios_soc_sleep_spans(spans, sizeof(spans));

		snprintf(line, sizeof(line), "sleep: spans: %s\n", spans);
		loader_log_line(line);
		if (by == kSleepByHeld) {
			gSleepHeldEnds++;
			gSleepHeldNow = well >= kSleepHeldWell ? gSleepHeldSpans : MIN(2 * gSleepHeldNow, (uint32_t) kSleepHeldMost);
		} else if (well >= kSleepHeldWell) {
			gSleepHeldNow = gSleepHeldSpans;
		}
	}
	if (by == kSleepByHeld) {
		/* (no SoC sleep any more: dark, powerd sleeps again, the link handed over anew) */
		gSleeps.dark++;
		snprintf(line, sizeof(line), "sleep: cut short: the SoC stays up: a dark wake; the next one's limit is %u spans\n",
		    gSleepHeldNow);
		loader_log_line(line);
		root->claimSystemWakeEvent(this, kIOPMWakeEventSource, "hakios sleep held");
		gDarkWokeAt = mach_absolute_time();
	} else if (by == 27 && wifiRetry) {
		/* (the sleep cut short for the radio, awake at its start: dark, powerd sleeps again) */
		gSleeps.dark++;
		loader_log_line("sleep: cut short for Wi-Fi (not at rest at the start): a dark wake\n");
		root->claimSystemWakeEvent(this, kIOPMWakeEventSource, "hakios wifi retry");
		gDarkWokeAt = mach_absolute_time();
	} else if (by == 27 && alarm >= 0) {
		/*
		 * An alarm's time: a dark wake, whichever key brought it. powerd sends every scheduled wake as
		 * WakeByCalendarDate, the push service's keepalive and the activity scheduler's alike (run-20261127-063920:
		 * six in seven minutes, UserVisible 0); what has something to show (an alarm clock's alert) lights the display
		 * itself, as on an iPhone.
		 */
		alarmFired(alarm);
		gSleeps.by_alarm++;
		gSleeps.dark++;
		snprintf(line, sizeof(line), "sleep: the alarm %s ended it (a dark wake)\n",
		    alarm == kAlarmKinds ? kIOPMSettingDebugWakeRelativeKey : gAlarmKeys[alarm]);
		loader_log_line(line);
		root->claimSystemWakeEvent(this, kIOPMWakeEventSource, "hakios alarm");
		gDarkWokeAt = mach_absolute_time();
	} else if (by == 27 || by == 513) {
		/*
		 * The power key (the PMIC arbiter's line), and the test's timer standing in for it: the user's wake. Without
		 * the claim the root domain took a dark wake, the display stayed off and nothing drew (run-20261126-040608:
		 * presents 955 -> 955). requestUserActive() is powerd's message to light the display (no display wrangler on
		 * this platform).
		 */
		root->claimSystemWakeEvent(this, kIOPMWakeEventSource | kIOPMWakeEventUserPME,
		    by == 27 ? "hakios sleep test timer" : "hakios power key");
		root->requestUserActive(this, by == 27 ? "sleep test wake" : "power key wake");
	} else {
		/*
		 * Step 3: any other wake source (the dozing radio's MSI, an LPI; its WAKE#, 651) is a dark wake: the display
		 * stays off, what woke it is handled (the radio's frames, a sweetd request), and powerd sleeps the system again.
		 */
		bool dsp = hakios_adsp_wake_intid != NULL && by == hakios_adsp_wake_intid();
		bool usb = hakios_usb_wake_intid != NULL && by == hakios_usb_wake_intid();

		gSleeps.dark++;
		gSleeps.by_ipcc += dsp;
		gSleeps.by_usb += usb;
		root->claimSystemWakeEvent(this, kIOPMWakeEventSource,
		    (by == 651 || by >= 8192) ? "hakios wifi wake" : dsp ? "hakios IPCC wake" : usb ? "hakios USB wake" :
		    "hakios wake source");
		gDarkWokeAt = mach_absolute_time();
	}
}

/*
 * A charger plugged in (battery.c, as the DSP's battery manager or the loader's cache first says so): the display comes
 * on, as on an iPhone. Asleep, the battery manager's notice rang the DSP's doorbells, a dark wake (above); this makes it
 * the user's. Awake with the display off, the same. (requestUserActive() is a message to powerd: any thread.)
 */
extern "C" void
hakios_charger_arrived(void)
{
	IOPMrootDomain * root = IOService::getPMRootDomain();

	if (root == NULL || gThePE == NULL) {
		return;
	}
	gSleeps.charger_lit++;
	loader_log_line("sleep: a charger plugged in: the display on\n");
	root->requestUserActive(gThePE, "charger plugged in");
}

/*
 * Wakes asked for while the system sleeps: the alarms and powerd's maintenance, which on an iPhone the real-time
 * clock's driver takes (the same settings of the power management's root domain): a date for each kind, and the
 * debug wake so many seconds after sleeping. The earliest of them, at the time of day above, is given to the sleeping
 * processor as an interval (osfmk/arm64/psci_smp.c) when the system goes to sleep: quiesceCPU(). syssleep=2 alone; the
 * default sleep has its own (alarmsRegister()).
 */
enum { kWakeCalendar, kWakeMaintenance, kWakeSleepService, kWakeKinds };
static long gWakeUTC[kWakeKinds];       /* seconds since 1970; 0: none */
static long gWakeRelative;              /* seconds after sleeping; 0: none */

/* An IOPMCalendarStruct (UTC) in seconds since 1970; 0 for one without a year (a wake taken back). */
static long
calendarSeconds(const IOPMCalendarStruct * c)
{
	long y = (long) c->year, m = c->month, d = c->day;

	if (c->year == 0 || m < 1 || m > 12 || d < 1 || d > 31) {
		return 0;
	}
	/* days from 1970-01-01 to that date (the proleptic Gregorian calendar, Howard Hinnant's days_from_civil) */
	y -= m <= 2;
	long era = (y >= 0 ? y : y - 399) / 400;
	long yoe = y - era * 400;
	long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	long days = era * 146097 + doe - 719468;

	return days * 86400 + c->hour * 3600 + c->minute * 60 + c->second;
}

static IOReturn
wakeSetting(OSObject * target, const OSSymbol * type, OSObject * value, uintptr_t refcon)
{
	OSData * data = OSDynamicCast(OSData, value);
	OSNumber * number = OSDynamicCast(OSNumber, value);
	long secs = 0;

	if (data != NULL && data->getLength() == sizeof(IOPMCalendarStruct)) {
		secs = calendarSeconds((const IOPMCalendarStruct *) data->getBytesNoCopy());
	}
	if (refcon < kWakeKinds) {
		gWakeUTC[refcon] = secs;
	} else if (number != NULL) {
		gWakeRelative = (long) number->unsigned32BitValue();
	}
	findBootEpoch();
	IOLog("GenericARMPE: a wake asked for: %s, %ld s from now\n", type->getCStringNoCopy(),
	    refcon < kWakeKinds ? (secs != 0 ? secs - (gBootEpoch + hwSeconds()) : 0) : gWakeRelative);
	return kIOReturnSuccess;
}

static void
registerWakeSettings(void)
{
	static const char * const names[kWakeKinds + 1] = {
		kIOPMSettingAutoWakeCalendarKey, kIOPMSettingMaintenanceWakeCalendarKey, kIOPMSettingSleepServiceWakeCalendarKey,
		kIOPMSettingDebugWakeRelativeKey,
	};
	IOPMrootDomain * root = IOService::getPMRootDomain();
	OSObject * handle = NULL;

	if (root == NULL) {
		IOLog("GenericARMPE: no power management root: wakes asked for are not kept\n");
		return;
	}
	for (uintptr_t i = 0; i <= kWakeKinds; i++) {
		const OSSymbol * one[2] = { OSSymbol::withCString(names[i]), NULL };

		if (root->registerPMSettingController(one, wakeSetting, NULL, i, &handle) != kIOReturnSuccess) {
			IOLog("GenericARMPE: %s cannot be taken\n", names[i]);
		}
		/* (the handle is kept for the system's life: nothing here gives the settings back) */
		one[0]->release();
	}
}

/* At the system's sleep, on the boot processor alone: the earliest wake asked for, as mach_absolute_time(). */
static void
scheduledWake(void)
{
	long now = gBootEpoch + hwSeconds(), earliest = 0;
	uint64_t interval;

	for (int i = 0; i < kWakeKinds; i++) {
		if (gWakeUTC[i] != 0 && (earliest == 0 || gWakeUTC[i] < earliest)) {
			earliest = gWakeUTC[i];
		}
	}
	if (gWakeRelative != 0 && (earliest == 0 || now + gWakeRelative < earliest)) {
		earliest = now + gWakeRelative;
	}
	if (earliest == 0) {
		psci_sleep_wake_at = 0;
		return;
	}
	nanoseconds_to_absolutetime((uint64_t) (earliest > now ? earliest - now : 0) * NSEC_PER_SEC, &interval);
	psci_sleep_wake_at = mach_absolute_time() + interval;
}

/* Device-tree nodes to drop entirely. */
const char *
GenericARMPE::deleteList(void)
{
	return "('packages', 'psuedo-usb', 'psuedo-hid', 'multiboot', 'rtas')";
}

/* Top-level nodes that describe boot state rather than devices: no nubs for these. */
const char *
GenericARMPE::excludeList(void)
{
	return "('chosen', 'memory', 'options', 'aliases', 'defaults', 'pram', 'cpus')";
}

/*
 * hw.machine. On Apple's devices it is the product type ("iPhone10,3"), from the device tree's
 * "model", and Darwin decides from it what kind of device it is on: with anything it does not know
 * MobileGestalt settles for an iPod touch.
 */
bool
GenericARMPE::getMachineName(char * name, int maxLength)
{
	uint32_t real = 1;

	/*
	 * hw.machine is the model the loader put into the device tree, "iPhone10,3". It has to
	 * begin with "iPhone": CoreFoundation picks the device-specific variants of resources
	 * (Something~iphone.plist, Key~iphone in an Info.plist) by this string, and for a name it
	 * does not know it picks none at all -- Control Center, for one, then lays its modules out
	 * without their sizes. (boot-arg machine_name=0: the plain "arm64" this used to be.)
	 */
	PE_parse_boot_argn("machine_name", &real, sizeof(real));
	if (!real || !IODTPlatformExpert::getMachineName(name, maxLength) || name[0] == 0) {
		strlcpy(name, "arm64", maxLength);
	}
	return true;
}
