/*
 * HakiosGPU: the phone's Adreno for programs to draw with.
 *
 * bsd/dev/board/adreno.c wakes the GPU and, with boot-arg adreno_keep=1, keeps it on and
 * starts this service. A program that opens it speaks the interface of Linux's msm DRM driver,
 * the one Mesa's freedreno knows: every request of that interface is a call of the user client
 * with the request's number as the selector and the request's structure passed in and back
 * (userland: components/metal/tools/mesa/darwin-drm, which stands in for libdrm inside Mesa). What Linux does
 * with mmap() on the device is the client memory of the type that is the buffer's handle.
 *
 * What there is of the interface is what freedreno uses to draw: parameters, buffers (made,
 * told their address in the GPU's address space, mapped, given back), submission of command
 * buffers, and waiting for one to be done. A buffer is wired kernel memory entered into the 3D
 * core's SMMU context; it is zero when made, and write-combined: what the program writes goes to
 * memory, where the GPU reads it, and not into this processor's cache (as Linux maps them for
 * freedreno; boot-arg gpu_cached=1 makes them ordinary memory, pushed out of the cache whenever
 * the GPU is given something to do: see submit()).
 *
 * One request is not Linux's: a buffer that is the memory of an IOSurface (surfaceBuffer()), for
 * drawing into what the display shows and for reading pictures where other programs have drawn
 * them. Linux hands such memory around as file descriptors; here it has a name already. That
 * memory is ordinary, cached memory, which everybody else reads and writes as such.
 *
 * A730 completion interrupts wake fence waiters (gpu_irq=1; gpu_irq_wait=0 keeps polling). A6xx
 * and boots without gpu_irq=1 ask again five times a millisecond. Not here yet: more than one
 * program's worth of care (every client's buffers are in the one address space; a client that
 * goes takes its own away), fences and buffers as file descriptors. A GPU that has stopped
 * answering is reported (hakios_gpu_report()) and, with boot-arg gpu_recover=1 (on the A730
 * without it; gpu_recover=0 turns it off), reset and started again, so that what was outstanding
 * is all that is lost: what that does and which source says so is at hakios_gpu_recover() in
 * drivers/board/adreno.c. On the A730 the power worker also finds a core that has stopped when
 * nobody waits for it. Without recovery it stays stopped and nothing is waited for again.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <mach/mach_time.h>
#include <mach/task_policy.h>
#include <mach/vm_param.h>
extern "C" void flush_dcache64(addr64_t addr, unsigned count, int phys);
/* osfmk/arm/pmap/pmap.c: whether programs have touched a page (VM_MEM_REFERENCED, VM_MEM_MODIFIED), and that cleared */
extern "C" boolean_t pmap_clear_refmod_unwired(ppnum_t pn);
extern "C" unsigned int pmap_get_refmod(ppnum_t pn);
#include <sys/kdebug.h>                 /* IMP_TASK_POLICY_ROLE */
#include <sys/systm.h>
#include <sys/sysctl.h>

#include "MiniIOSurface.h"
#include "../../bsd/dev/board/frame_times.h"
#include <vm/vm_kern_xnu.h>             /* kmem_alloc for the allocation diagnostic (gemNew) */
extern "C" unsigned int vm_page_free_count, vm_page_wire_count;

extern "C" void hakios_tl(const char * format, ...) __printflike(1, 2);

extern "C" {
/* bsd/dev/board/adreno.c ("the GPU kept on"; declared in bsd/sys/board/input.h, which is not seen from here) */
bool hakios_gpu_ready(void);
bool hakios_gpu_parameter(uint32_t which, uint64_t * value);
uint64_t hakios_gpu_address(uint64_t size, uint64_t phys, uint64_t piece);
void hakios_gpu_address_free(uint64_t address, uint64_t size);
void hakios_gpu_space(uint64_t * used, uint32_t * live, uint64_t * largest, unsigned * holes, unsigned * most,
    uint64_t * lost, uint32_t * refused);
extern uint32_t gpu_va;                 /* boot-arg gpu_va: 0 as before, 1 describe the addresses, 2 also guard them */
bool hakios_gpu_map(uint64_t address, uint64_t phys, bool read_only, bool coherent);
bool hakios_gpu_coherent(void);
void hakios_gpu_mapped(uint64_t address, uint64_t size);
unsigned hakios_gpu_piece_largest(void);
/* osfmk/vm/vm_resident.c: the pages of this thread's next allocation set aside in pieces */
bool hakios_pieces_begin(vm_size_t size, unsigned largest, bool down);
void hakios_pieces_end(void);
void hakios_gpu_pages_line(char * line, size_t size);
bool hakios_gpu_unmap(uint64_t address, uint64_t size);
void hakios_gpu_to_memory(void * start, uint64_t size);
uint32_t hakios_gpu_submit(const uint64_t * addresses, const uint32_t * words, uint32_t count);
extern uint32_t gpu_log;
bool hakios_gpu_done(uint32_t fence);
bool hakios_gpu_irq_active(void);
extern uint32_t hakios_gpu_fence_event;
uint32_t hakios_gpu_last(void);
void hakios_gpu_worked(uint64_t * microseconds, uint32_t * submissions, uint32_t by[7]);
/* whose a submission is, and the window server's part of the GPU's time (board/adreno_usage.h, whose ADRENO_SENT_* these are) */
#define GPU_SENT_WINDOW_SERVER  1u
#define GPU_SENT_PROGRAM        2u
void hakios_gpu_sent_by(uint32_t fence, uint32_t who);
void hakios_gpu_front_sent(uint32_t fence);
/* osfmk/kern/policy_internal.h, which is not seen from here; the role is RunningBoard's word on which app is in front */
int proc_get_effective_task_policy(task_t task, int flavor);
void hakios_gpu_window_server(char * line, size_t size);
void hakios_gpu_deadline_line(char * line, size_t size);
void hakios_gpu_report(const char * why);
bool hakios_gpu_watched(void);
void hakios_gpu_ib(uint64_t ib[2]);
static void gpuSayWhose(void);
bool hakios_gpu_recover(void);
int hakios_gpu_hang_test(int kind);
int hakios_gpu_temp_test(int millidegrees);
int hakios_gpu_temp_test_value(void);
void hakios_gpu_recover_line(char * line, size_t size);
void hakios_gpu_stop(void);
bool hakios_gpu_power_start(void);
uint32_t hakios_gpu_power_tick(void);
int hakios_gpu_slumber_now(void);
int hakios_gpu_dcvs_control(unsigned kind, int value, bool write);
void hakios_gpu_dcvs_line(char * line, size_t size);
int hakios_gpu_ifpc_control(int value, bool write);
void hakios_gpu_ifpc_line(char * line, size_t size);
int hakios_gpu_slumber_control(int value, bool write);
void hakios_gpu_slumber_line(char * line, size_t size);

void HakiosGPUStart(void);
void HakiosGPUStop(void);
void MiniIOMobileFramebufferShow(const uint8_t * pixels, uint32_t width, uint32_t height, uint32_t rowBytes);
void MiniIOMobileFramebufferPanel(uint32_t * width, uint32_t * height);
}

/* Linux's include/uapi/drm/msm_drm.h and drm.h: the requests' numbers and structures. */
enum {
	kDrmGemClose            = 0x09,
	kMsmGetParam            = 0x40,
	kMsmSetParam            = 0x41,
	kMsmGemNew              = 0x42,
	kMsmGemInfo             = 0x43,
	kMsmGemCpuPrep          = 0x44,
	kMsmGemCpuFini          = 0x45,
	kMsmGemSubmit           = 0x46,
	kMsmWaitFence           = 0x47,
	kMsmGemMadvise          = 0x48,
	kMsmSubmitQueueNew      = 0x4a,
	kMsmSubmitQueueClose    = 0x4b,
	kMsmSubmitQueueQuery    = 0x4c,
	kHakiosSurfaceWritten  = 0x79,         /* ours: which submission last wrote an IOSurface's pixels */
	kHakiosBootProgress    = 0x7a,         /* ours: how far the window server's shaders are, for the boot screen's bar */
	kHakiosUserMemory      = 0x7b,         /* ours: pages of the caller's own as a buffer (Linux's userptr: arcturus-engine, Turnip) */
	kHakiosHost            = 0x7c,         /* ours: pages of the caller's own memory as a buffer (Metal's no-copy buffers) */
	kHakiosGPUWorked       = 0x7d,         /* ours: how long the 3D core itself has worked, and on how many */
	kHakiosSurface         = 0x7e,         /* ours: an IOSurface's memory as a buffer */
	kHakiosShow            = 0x7f,         /* ours: pixels of the caller's onto the panel, to see a test's result */
};

struct msm_timespec {
	int64_t seconds, nanoseconds;           /* of the clock that goes on while the machine sleeps */
};
struct msm_param {
	uint32_t pipe, param;
	uint64_t value;
	uint32_t len, pad;
};
struct msm_gem_new {
	uint64_t size;
	uint32_t flags, handle;
};
struct msm_gem_info {
	uint32_t handle, info;
	uint64_t value;
	uint32_t len, pad;
};
struct msm_gem_cpu_prep {
	uint32_t handle, op;
	struct msm_timespec timeout;
};
struct msm_gem_submit_cmd {
	uint32_t type, submit_idx, submit_offset, size, pad, nr_relocs;
	uint64_t relocs;
};
struct msm_gem_submit_bo {
	uint32_t flags, handle;
	uint64_t presumed;
};
struct msm_gem_submit {
	uint32_t flags, fence, nr_bos, nr_cmds;
	uint64_t bos, cmds;
	int32_t fence_fd;
	uint32_t queueid;
	uint64_t in_syncobjs, out_syncobjs;
	uint32_t nr_in_syncobjs, nr_out_syncobjs, syncobj_stride, pad;
};
struct msm_wait_fence {
	uint32_t fence, flags;
	struct msm_timespec timeout;
	uint32_t queueid;
};
struct msm_gem_madvise {
	uint32_t handle, madv, retained;
};
struct msm_submitqueue {
	uint32_t flags, prio, id;
};
struct msm_submitqueue_query {
	uint64_t data;
	uint32_t id, param, len, pad;
};
struct drm_gem_close {
	uint32_t handle, pad;
};
struct hakios_user_memory {
	uint64_t address, size;                 /* in the caller, in whole pages */
	uint32_t handle;                        /* back: the buffer */
	uint32_t flags;
};
/*
 * kHakiosHost: `bytes` of the caller's memory from `address` (both 4 KB aligned) as a buffer: the pages are wired and entered
 * into the GPU's address space for as long as the buffer is there, and pushed out of the cache before every submission that
 * names the buffer (the memory is the program's ordinary, cached memory). Back: the buffer.
 */
struct hakios_host {
	uint64_t address;
	uint64_t bytes;
	uint32_t handle;
	uint32_t flags;                         /* MSM_BO_GPU_READONLY, or 0 */
};
#define GPU_BUFFER_HOST         0x40000000u     /* in gpu_buffer.flags: a kHakiosHost buffer (never kept for another) */

struct hakios_surface {
	uint32_t surface;                       /* the IOSurface's ID */
	uint32_t handle;                        /* kHakiosDescribe: no buffer is wanted; else, back: the buffer, */
	uint64_t size;                          /* how big it is, */
	uint32_t offset, rowBytes;              /* where the pixels start in it and how long a row of them is, */
	uint32_t width, height, pixelFormat, planes;    /* and what they are */
};
/* `planes`: a compressed frame of the window server's (scanout_ubwc.h): `offset` is its flag data's, rowBytes its pixels' */
#define kHakiosSurfaceCompressed 0x80000000u
/* kHakiosSurfaceWritten: a program that keeps a copy of a surface's pixels makes it again when this has moved: the GPU's
 * writes move no seed (minisurf_shared), which only a lock does */
struct hakios_surface_written {
	uint32_t surface;                       /* the IOSurface's ID */
	uint32_t written;                       /* back: the last submission that wrote it, 0 none */
};
struct hakios_show {
	uint64_t pixels;
	uint32_t width, height, rowBytes, pad;
};
/* kHakiosBootProgress: DONE of EXPECTED of the window server's shaders, looked up or compiled before its first frame:
 * the bar under the boot logo (osfmk/console/video_console.c, hakios_boot_progress; nothing where there is none) */
struct hakios_boot_progress {
	uint32_t done, expected;
};
extern "C" void hakios_boot_progress(uint32_t done, uint32_t expected);
/*
 * kHakiosGPUWorked: the GPU's own side of a measurement a program makes with its own clock.
 *
 * A program timing this driver (components/metal/src/metal_drv_test.m --time) can measure only wall
 * time: the whole of a draw, which is its own work, this ioctl, the submission, the core's
 * execution and the wait. Nothing it can reach says how much of that was the core -- and the
 * kernel has known all along, because bsd/dev/board/adreno.c times every submission off
 * CP_ALWAYS_ON_COUNTER (19.2 ticks a microsecond) and until now only ever printed it. This
 * request hands the same three numbers to the program, so the subtraction happens where the
 * two halves are both in hand instead of in whoever reads the log afterwards.
 *
 * It RESETS what it reports, which is hakios_gpu_worked()'s own contract ("since this was
 * last asked") and is what makes it useful: a caller reads once to zero the counters, does the
 * work it wants to price, and reads again. Two consequences, and they are the whole of the
 * sharp edge: two programs asking at once each get a part of the truth, and the kernel's own
 * five-second report in submit() below shares the same counters -- so a boot that reads this
 * will see gaps in those lines, and that is expected rather than a fault.
 */
struct hakios_worked {
	uint64_t microseconds;                  /* the core's own time on the submissions counted here */
	uint32_t submissions;                   /* how many of them it timed; 0 means nothing finished since */
	uint32_t by[7];                         /* ... of which under 0.1, 0.25, 0.5, 1, 2, 4 ms, and longer */
};

#define kHakiosDescribe        0xffffffffu

#define MSM_INFO_GET_OFFSET     0
#define MSM_INFO_GET_IOVA       1
#define MSM_INFO_SET_NAME       2
#define MSM_INFO_SET_IOVA       4
#define MSM_INFO_GET_FLAGS      5
#define MSM_BO_GPU_READONLY     0x00000002
#define MSM_BO_CACHED_COHERENT  0x00080000      /* back from userBuffer(): the GPU goes by the processors' caches */
#define MSM_PREP_NOSYNC         0x04
#define MSM_SUBMIT_CMD_BUF      1
#define MSM_SUBMIT_FENCE_FD_OUT 0x20000000

#define MSM_SUBMIT_BO_READ      0x0001          /* a submission's buffer flags: read by it ... */
#define MSM_SUBMIT_BO_WRITE     0x0002          /* ... written by it */
#define GPU_BUFFERS             8192            /* a client's, at most */
#define GPU_BUFFER_MAX          (1024u << 20)   /* (Metal's maxBufferLength; Geekbench 7's path tracer has its scene in one of 547 MB) */
#define GPU_SUBMIT_CMDS         128
#define GPU_IB_WORDS_MOST       0xfffffu        /* CP_INDIRECT_BUFFER's size field: 20 bits */

/*
 * Whether a refusal of a client's request is still said in the log: the first 64 of a boot. Any program may open the GPU
 * and ask what it likes as often as it likes, and every refusal was a line -- the kernel's log filled by one loop.
 */
static bool
gpuRefusalSaid(void)
{
	static volatile uint32_t said;

	return OSIncrementAtomic((volatile SInt32 *) &said) < 64;
}
#define GPU_SUBMIT_BOS          8192
#define GPU_SHOWN_WAIT_MS       30              /* a submission waits for the display's copy of its surface this long at most */
#define GPU_PACKED_WAIT_MS      100             /* ... or for a compressed frame on the panel: half drawn it is no tear, it cannot be read */
extern "C" void hakios_fb_frame_event(char kind, uint32_t sid, uint32_t value);
extern "C" void hakios_fb_drawn_into(const MiniIOSurface * s);       /* MiniIOMobileFramebuffer.cpp */
uint32_t hakios_gpu_packed_waits[2];            /* (such waits past GPU_SHOWN_WAIT_MS, and past this: fb_ubwc_state) */
#define GPU_SUBMIT_BO_TRACK     0x8000u         /* a submission's buffer flag (Turnip's darwin transport): named for the surface's
                                                 * "drawn" mark only, not to be pushed out of the cache here (the plugin does) */
#define GPU_PATIENCE_MS         5000            /* for a buffer or a submission that somebody waits for without a limit */
#define GPU_ASK_AGAIN_US        200             /* while waiting for the core: how long between two looks at how far it is */
#define GPU_PUSH_AGAIN_MS       16              /* a surface is pushed out of the cache again for a submission this long after the last (4 ms was 8 MB a submission, 2.4 GB/s on the home screen; 100 ms left a writer that does not say so stale for a tenth of a second, black or old blocks that flicker: one frame) */

/*
 * boot-arg gpu_push_track (default 1): a surface of our own memory is pushed out of the cache before a submission only
 * where a program has read or written its pages since the last push (all of it the first time). Neither its seed nor
 * the time since the last push (GPU_PUSH_AGAIN_MS) counts: a lock without a touch leaves nothing in the cache, and a
 * touch without a lock is seen all the same. The pmap says which pages were touched: each push takes the access flag
 * and write access from the programs' mappings of the pages it pushes (pmap_clear_refmod_unwired), so a program that
 * reads or writes one afterwards faults once and the page is marked (arm_fast_fault). The window server's ~10 MB screen
 * surfaces, which only the GPU draws, came round every ~25 ms at 120 Hz and were pushed out on every use: 5-11 MB and
 * 160-340 us a submission. A read counts as a touch too: a program's cached lines of a page the GPU then draws again
 * would be the old picture. 0: the rule before, by seed, mapping and age.
 */
static TUNABLE(uint32_t, gGPUPushTrack, "gpu_push_track", 1);
#define GPU_PAGE_TOUCHED        0x03            /* pmap_get_refmod(): VM_MEM_MODIFIED | VM_MEM_REFERENCED */
#define GPU_PUSH_MAKERS         8               /* makers of surfaces the 5-second line names (the rest: "others") */
enum { GPU_PUSH_SEED, GPU_PUSH_FIRST, GPU_PUSH_TOUCHED, GPU_PUSH_SEEN, GPU_PUSH_AGE, GPU_PUSH_REASONS };

static IOLock * gGPULock;                       /* around everything that is the GPU's (hakios_gpu_...) */
static bool gGPUReported;
/* gpu_irq_wait=0: keep polling even with gpu_irq=1 (default 1: sleep on completion interrupts). */
static TUNABLE(uint32_t, gGPUIRQWait, "gpu_irq_wait", 1);
static uint32_t gGPUIRQSleeps, gGPUIRQWakeups, gGPUIRQFallbacks;
static bool gGPUCached;                         /* boot-arg gpu_cached=1 */
/*
 * boot-arg gpu_fair_ms=N: the GPU has one ring and no preemption, so a program that hands it frame after frame (the wallpaper's
 * 40-55 ms ones, widgets) has the window server's frames wait behind all of them. Every program but the window server
 * (backboardd) then submits only once its last submission is done, or N milliseconds have gone by: at most one of its
 * submissions is ahead of the window server's next. (0: off; 30 by default -- board/adreno.c has the numbers.)
 */
extern "C" uint32_t hakios_gpu_fair_ms;       /* (board/adreno.c, where sysctl kern.hakios.gpu_fair_ms changes it) */
#define gGPUFairMs hakios_gpu_fair_ms
/*
 * gpu_turn_us (adreno_turn.h): gpu_fair_ms leaves one submission of each program ahead of the window server's next
 * frame. Of those, the ones that would hold that frame up are given after it. Not a program's full-screen picture: that
 * is what the frame is for. (0, off, by default: board/adreno.c.)
 */
#include "adreno_turn.h"
extern "C" uint32_t hakios_gpu_turn_us;
extern "C" uint32_t hakios_gpu_took(uint32_t fence);
#define GPU_TURN_LEAST_US       300u                    /* work shorter than this holds nobody up */
#define GPU_TURN_MOST_US        3000u                   /* ... and longer than this is waited with for no longer */
static struct adreno_turn gGPUTurn;                     /* (with the lock) */
static uint32_t gGPUTurnWaits, gGPUTurnMissed;          /* work that waited so; and of it, that whose frame did not come */
static uint64_t gGPUTurnWaited;
extern "C" void hakios_cputop_start(void);
extern "C" void hakios_display_poll_settle(void);
static uint64_t gGPUFairWaits, gGPUFairWaited;  /* submissions that waited so, and for how long together (absolute time) */

/*
 * gpu_dcvs_policy: a program's full-screen frames, told to the GPU's speed (board/adreno.c). A surface counts from a
 * quarter of the display's pixels on: a game draws at less than the screen's size.
 */
extern "C" uint32_t hakios_gpu_dcvs_policy;
extern "C" void hakios_gpu_app_frame(uint32_t fence);
static uint32_t gGPUAppPixels = 370944;         /* (828 x 1792 / 4 until the display's driver says) */

static bool
gpuAppSized(const MiniIOSurface * surface)
{
	return (uint64_t) surface->info.width * surface->info.height >= gGPUAppPixels;
}

/* The display's driver (MiniIOMobileFramebuffer.cpp) is about to show SURFACE, on a display of so many pixels. */
void
hakiosGPUShowing(const MiniIOSurface * surface, uint32_t pixels)
{
	if (hakios_gpu_dcvs_policy == 0 || gGPULock == NULL || surface->drawn == 0) {
		return;
	}
	gGPUAppPixels = pixels / 4;
	if (gpuAppSized(surface)) {
		IOLockLock(gGPULock);
		hakios_gpu_app_frame(surface->drawn);
		IOLockUnlock(gGPULock);
	}
}
static TUNABLE(uint32_t, gGPUClientSnapshot, "gpu_client_snapshot", 1);
static bool gGPUSaidSetIova;                    /* MSM_INFO_SET_IOVA has been refused out loud once */

/* What the last seconds' submissions were and cost here, for the log. */
static struct {
	uint64_t since, flushing, waiting, taking;      /* times of the processor's clock */
	uint64_t flushed;                       /* bytes sent out of the cache */
	uint32_t submissions, commands, buffers, surfaces, waits, over;
	uint32_t made, given_again;             /* buffers of their own made for programs, and of those kept ones given again */
	uint64_t making;                        /* ... and the time it took to make the others */
	uint32_t shownWaits;                    /* submissions that waited for the display's copy of a surface they draw into */
	/*
	 * Of `flushed`, surfaces' bytes by why they were pushed out and by their makers (GPU_PUSH_MAKERS of them; the rest
	 * together as "others"), and the surfaces' bytes that gpu_push_track found nobody had touched and left alone.
	 */
	struct {
		char name[17];
		uint64_t by[GPU_PUSH_REASONS];
	} makers[GPU_PUSH_MAKERS + 1];
	uint64_t untouched;
	uint32_t rearmed, refused;              /* pages given back to the pmap's watch; surfaces it would not watch (wired) */
	uint64_t rearming;                      /* ... and the time that took */
} gGPUStat;

/* With the lock held: BYTES of a surface of MAKER's pushed out of the cache, for REASON (gGPUStat.makers). */
static void
gpuPushCounted(const char * maker, unsigned reason, uint64_t bytes)
{
	unsigned i;

	maker = maker[0] != '\0' ? maker : "?";
	for (i = 0; i < GPU_PUSH_MAKERS && gGPUStat.makers[i].name[0] != '\0'; i++) {
		if (strncmp(gGPUStat.makers[i].name, maker, sizeof(gGPUStat.makers[i].name)) == 0) {
			break;
		}
	}
	if (i < GPU_PUSH_MAKERS && gGPUStat.makers[i].name[0] == '\0') {
		strlcpy(gGPUStat.makers[i].name, maker, sizeof(gGPUStat.makers[i].name));
	}
	gGPUStat.makers[i].by[reason] += bytes;         /* (i == GPU_PUSH_MAKERS: the others) */
}

/* Wait for the 3D core to be done with submission `fence`; with the lock held, which is let go of while waiting. */
static bool
gpuWait(uint32_t fence, uint64_t milliseconds)
{
	uint64_t began = mach_absolute_time(), patience;
	bool fallback = false;

	nanoseconds_to_absolutetime(milliseconds * NSEC_PER_MSEC, &patience);
	for (uint32_t iter = 0;; iter++) {
		if (hakios_gpu_done(fence)) {
			if (fallback) {
				gGPUIRQFallbacks++;
			}
			if (iter != 0) {
				gGPUStat.waits++;
				gGPUStat.waiting += mach_absolute_time() - began;
			}
			return true;
		}
		/* Stop can run while this waiter has dropped the lock; do not sleep on dead hardware. */
		if (!hakios_gpu_ready()) {
			return false;
		}
		if (mach_absolute_time() - began >= patience || gGPUReported) {
			break;                  /* (a GPU that has stopped answering is not waited for again) */
		}
		fallback = false;
		if (gGPUIRQWait && hakios_gpu_irq_active()) {
			uint64_t interval, deadline, now;

			nanoseconds_to_absolutetime(10 * NSEC_PER_MSEC, &interval);
			deadline = began + patience;
			now = mach_absolute_time();
			if (now >= deadline) {
				break;
			}
			if (deadline - now > interval) {
				deadline = now + interval;
			}
			/* Register BEFORE the predicate check: IRQs do not take gGPULock. */
			wait_result_t result = assert_wait_deadline((event_t)&hakios_gpu_fence_event, THREAD_UNINT, deadline);
			if (result == THREAD_WAITING) {
				if (hakios_gpu_done(fence) || !hakios_gpu_irq_active() || !hakios_gpu_ready()) {
					clear_wait(current_thread(), THREAD_AWAKENED);
					continue;
				}
				gGPUIRQSleeps++;
				IOLockUnlock(gGPULock);
				result = thread_block(THREAD_CONTINUE_NULL);
				IOLockLock(gGPULock);
				fallback = result == THREAD_TIMED_OUT;
				if (result == THREAD_AWAKENED) {
					gGPUIRQWakeups++;
				}
			}
		} else {
			const uint32_t askUs = iter < 8 ? 50 : iter < 16 ? 100 : GPU_ASK_AGAIN_US;

			IOLockUnlock(gGPULock);
			delay_for_interval(askUs, NSEC_PER_USEC);
			IOLockLock(gGPULock);
		}
	}
	/*
	 * A wait of a second or more that came to nothing: the core has stopped answering. What it
	 * and its SMMU context say is put down, and then, with boot-arg gpu_recover=1, the core is
	 * reset and started again, which gives up the submission that hung and leaves later ones
	 * the core's own. Without that -- or if it does not work -- nothing is waited for again in
	 * this run: a GPU that may yet write memory of ours is given nothing more. Either way this
	 * wait has failed, and says so: the submission did not finish.
	 * Not on a GPU whose power worker looks for hangs (hakios_gpu_watched()): it tells a core that
	 * has stopped from one with much to do, and a program's patience does not.
	 */
	if (milliseconds >= 1000 && !gGPUReported && !hakios_gpu_watched()) {
		hakios_gpu_report("no answer");
		gpuSayWhose();
		gGPUReported = !hakios_gpu_recover();
	}
	return false;
}

/*
 * How long the kernel waits for a submission's end when it cannot go on without it: a second on a GPU that only such a
 * wait finds stopped; as long as it takes, a minute at most, where every submission ends (hakios_gpu_watched()).
 */
static uint64_t
gpuEndMs(void)
{
	return hakios_gpu_watched() ? 60000 : 1000;
}

/*
 * With two rings: every one of `fences` (0s left out) done, in `milliseconds` together -- as gpuWait, of which this is
 * one call a fence, each with what is left of the time.
 */
static bool
gpuWaitList(const uint32_t * fences, unsigned count, uint64_t milliseconds)
{
	uint64_t began = mach_absolute_time(), ns, used;

	for (unsigned i = 0; i < count; i++) {
		if (fences[i] == 0) {
			continue;
		}
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
		used = ns / NSEC_PER_MSEC;
		if (!gpuWait(fences[i], used < milliseconds ? milliseconds - used : 0)) {
			return false;
		}
	}
	return true;
}

bool
MiniIOSurfaceDrawn(MiniIOSurface * surface, uint64_t milliseconds)
{
	uint32_t fence = surface->whose()->drawn;
	bool done = true;

	if (fence != 0 && gGPULock != NULL) {
		IOLockLock(gGPULock);
		done = !hakios_gpu_ready() || gpuWait(fence, milliseconds);
		IOLockUnlock(gGPULock);
	}
	return done;
}

void
MiniIOSurfaceForProcessors(MiniIOSurface * surface)
{
	uint32_t drawn = surface->whose()->drawn, device = surface->whose()->deviceWrote;

	if (((drawn != 0 && drawn != surface->readDrawn) || device != surface->deviceRead) && surface->kpixels != NULL &&
	    surface->info.allocSize != 0) {
		flush_dcache64((addr64_t) (uintptr_t) surface->kpixels, surface->info.allocSize, FALSE);
		surface->readDrawn = drawn;
		surface->deviceRead = device;
	}
}


/*
 * The framebuffer's frames onto the panel by the GPU (fb_gpu, on by default with the GPU kept: MiniIOMobileFramebuffer.cpp;
 * the OnePlus 10 Pro's GPU-PRESENT-PLAN.md step 1). Without it the processors scale every frame onto the panel: some 2 ms
 * of three processors a frame for 1125 x 2436 into 1080 x 2412, 21 MB through their caches, and a GPU submission that
 * draws into a surface being copied waits for the copy (shownReading). Here the GPU's 2D engine does it, bilinear, in the
 * same ring as and after what was drawn into the surfaces: a submission of a few hundred words of the kernel's own, as
 * arcturus-engine's encodeCopy() does a scaled copy on the A730 (render.cpp), with turnip's r2d_* (tu_clear_blit.cc) for
 * what that does not write.
 *
 * The A7XX's (gen 7) registers only: the A6XX's 2D source registers are elsewhere and it is not tried (0: the processor
 * draws). The panel's memory is entered into the GPU's address space once; each surface shown is entered once and held,
 * a few at a time, and let go of when the GPU is done with it and it has not been shown for a while (CoreAnimation
 * draws into a few surfaces in turn; a surface made for every frame costs a mapping a frame).
 *
 * The 2D engine writes rows a multiple of 64 bytes apart (RB_2D_DST_PITCH counts 64-byte units), and this panel's are
 * 4320 bytes (1080 pixels; seen on the phone, 11 November). Two of them are 8640, 135 units. So the frame is scaled into
 * memory of the GPU's own with rows of 4352 bytes, and copied from there onto the panel by two blits that see the panel
 * as rows of two: the even rows are the left half of each, the odd rows the right half (from 4320 bytes on), each read
 * from every other row of the GPU's copy. Integer coordinates throughout, the filtering done once. A panel whose rows
 * are a multiple of 64 bytes already is scaled into directly.
 */
/* fb_gpu=2: as the default, and the 2D engine's TPL1_2D_SRC_CNTL written for each present (turnip does; see below) */
static TUNABLE(uint32_t, gGPUPresentMode, "fb_gpu", 1);
#define PRESENT_SLOTS           16             /* submissions of ours the GPU may be at, at most */
#define PRESENT_SLOT_WORDS      512             /* commands of one; its last 4 words: the GPU's clock at its start and end */
#define PRESENT_MAPS            12              /* surfaces kept in the GPU's address space (fb_video: a decoder's pool of frames too) */
#define PRESENT_TARGETS         5               /* memories frames are put into: the panel's, fb_flip's (up to three), plain rows for the processors */
#define PRESENT_IDLE_MS         1000            /* ... one not shown for so long is let go */
#define PRESENT_WAIT_MS         200             /* for a slot or a mapping the GPU is still at */

/* the registers (a6xx.xml, Mesa 25.0.7; A7XX- variants where there are two) and commands (adreno_pm4.xml) */
#define R2D_GRAS_BLIT_CNTL      0x8400
#define R2D_GRAS_SRC_TL_X       0x8401          /* .. SRC_BR_Y 0x8404, then GRAS_2D_DST_TL 0x8405, DST_BR 0x8406 */
#define R2D_RB_BLIT_CNTL        0x8c00
#define R2D_RB_UNKNOWN_8C01     0x8c01
#define R2D_RB_DST_INFO         0x8c17          /* .. RB_2D_DST lo, hi 0x8c18, RB_2D_DST_PITCH 0x8c1a */
#define R2D_RB_DST_FLAGS        0x8c20
#define R2D_SP_DST_FORMAT_A7XX  0xa9bf          /* (0xacc0 on the A6XX) */
#define R2D_SP_SRC_INFO_A7XX    0xb2c0          /* .. SIZE, SRC lo, hi, PITCH 0xb2c4 (0xb4c0 on the A6XX) */
#define R2D_SP_SRC_FLAGS_A7XX   0xb2ca
#define R2D_TPL1_SRC_CNTL_A7XX  0xb2d2
#define R2D_FMT_8888            0x30            /* FMT6_8_8_8_8_UNORM; swap WZYX (0) both ways: the bytes as they are */
#define R2D_FMT_HALF4           0x62            /* FMT6_16_16_16_16_FLOAT */
#define R2D_SWAP_BGRA           (1u << 10)      /* RB_2D_DST_INFO.COLOR_SWAP WXYZ: red at the third byte */
#define R2D_IFMT_UNORM8         0x10
#define R2D_BLIT_CNTL           (R2D_FMT_8888 << 8 | 0xfu << 20 | R2D_IFMT_UNORM8 << 24)
#define R2D_SRC_FILTER          (1u << 16)
#define R2D_SRC_UBWC            (3u << 8 | 1u << 12)    /* SP_PS_2D_SRC_INFO: TILE6_3 and FLAGS */
#define R2D_SRC_UNK20_UNK22     (1u << 20 | 1u << 22)
#define R2D_TEX_2D              (1u << 29)      /* TPL1_2D_SRC_CNTL.TYPE = A6XX_TEX_2D */
#define R2D_SOLID_COLOR         (1u << 7)       /* a6xx_2d_blit_cntl.SOLID_COLOR: the colour of RB_2D_SRC_SOLID_C0.. */
#define R2D_RB_SRC_SOLID_C0     0x8c2c          /* .. C3 0x8c2f */
#define PM4_THREAD_CONTROL      0x17
#define PM4_WAIT_FOR_IDLE       0x26
#define PM4_BLIT                0x2c
#define PM4_REG_TO_MEM          0x3e
#define PM4_EVENT_WRITE7        0x46
#define PM4_SET_MARKER          0x65
#define PM4_THREAD_BR           1u
#define PM4_CONCURRENT_BIN_DISABLE (1u << 27)
#define PM4_RM6_DIRECT_RENDER   1u
#define PM4_BLIT_OP_SCALE       3u
#define EV7_CCU_INVALIDATE_COLOR 25
#define EV7_CCU_CLEAN_COLOR     0x21
#define EV7_CACHE_INVALIDATE    0x33
#define REG_ALWAYS_ON_COUNTER   0x0980

struct present_map {
	MiniIOSurface *         surface;        /* held; NULL: a free place */
	uint64_t                address, size;
	uint32_t                fence;          /* the last present that reads it */
	uint64_t                used;
};

static struct {
	bool                    tried, ready;
	IOBufferMemoryDescriptor * commands;    /* PRESENT_SLOTS slots, write-combined */
	uint64_t                commandAddress;
	uint32_t                slotFence[PRESENT_SLOTS];
	unsigned                next;
	struct {
		uint64_t        phys, address, size;
	}                       targets[PRESENT_TARGETS];
	uint64_t                panelAddress;   /* the present's target (one of targets[]) */
	IOBufferMemoryDescriptor * staging;     /* the frame scaled, rows of stagingPitch bytes (NULL: scaled onto the panel itself) */
	uint64_t                stagingAddress;
	uint32_t                stagingPitch;
	struct present_map      maps[PRESENT_MAPS];
	struct {
		uint64_t        phys, size, address;
	}                       video;          /* fb_video: the display controller's memory for videos, entered once */
	/* since MiniIOSurfacePresentCost() was asked */
	uint32_t                presents, mapped, timed;
	uint64_t                submitting, gpuTicks;
} gPresent;
SYSCTL_DECL(_kern_hakios);
SYSCTL_UINT(_kern_hakios, OID_AUTO, gpu_irq_sleeps, CTLFLAG_RD | CTLFLAG_LOCKED, &gGPUIRQSleeps, 0, "GPU interrupt sleeps");
SYSCTL_UINT(_kern_hakios, OID_AUTO, gpu_irq_wakeups, CTLFLAG_RD | CTLFLAG_LOCKED, &gGPUIRQWakeups, 0, "GPU interrupt wait wakeups (recheck fence)");
SYSCTL_UINT(_kern_hakios, OID_AUTO, gpu_irq_fallbacks, CTLFLAG_RD | CTLFLAG_LOCKED, &gGPUIRQFallbacks, 0, "GPU fences completed on timed fallback checks");
/* kern.hakios.fb_gpu_state: 0 not tried yet, 1 ready, 2 not an A7XX, 3 no memory for the commands, 4 not entered into the GPU */
static uint32_t gPresentState;
SYSCTL_UINT(_kern_hakios, OID_AUTO, fb_gpu_state, CTLFLAG_RD | CTLFLAG_LOCKED, &gPresentState, 0, "fb_gpu: the GPU's present set up");
static uint32_t gPresentTotal;
SYSCTL_UINT(_kern_hakios, OID_AUTO, fb_gpu_presents, CTLFLAG_RD | CTLFLAG_LOCKED, &gPresentTotal, 0,
    "fb_gpu: frames the GPU drew put on the panel (its copy, or the window server's frame fetched as it is: fb_scanout)");

/* fb_scanout: a frame of the window server's, drawn by the GPU, shown by the display controller itself (MiniIOMobileFramebuffer.cpp) */
extern "C" void
hakios_gpu_present_scanned(void)
{
	OSIncrementAtomic((SInt32 *) &gPresentTotal);
}

/*
 * gpu-dcvs (board/adreno.c): the worker that has the GPU's speed follow its load, every 50 ms (250 ms while it idles at
 * the slowest), and its sysctls. Under gGPULock, as the submissions; never copied out with it held.
 */
static thread_call_t gDCVSCall;
static bool gDCVSRunning;
static bool gDCVSSlow;          /* the GPU in slumber: a look a second, up to a second late (with another wake) */

static void
dcvsTick(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint32_t ms;

	IOLockLock(gGPULock);
	ms = gDCVSRunning ? hakios_gpu_power_tick() : 0;
	if (ms != 0) {
		uint64_t deadline, leeway;

		gDCVSSlow = ms >= 1000;
		clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
		nanoseconds_to_absolutetime((uint64_t)ms * NSEC_PER_MSEC / (gDCVSSlow ? 1 : 5), &leeway);
		thread_call_enter_delayed_with_leeway(gDCVSCall, NULL, deadline, leeway, THREAD_CALL_DELAY_LEEWAY);
	} else {
		gDCVSRunning = false;
	}
	IOLockUnlock(gGPULock);
}

/*
 * The system's sleep (GenericARMPE::sleepKernel()): the GPU into slumber now, under gGPULock. 1 asleep, 0 awake, -1 no
 * GPU. The worker, slowed for slumber, finds it asleep at its next look.
 */
extern "C" int hakios_gpu_sleep_now(void);
extern "C" int
hakios_gpu_sleep_now(void)
{
	int r;

	if (gGPULock == NULL || !gDCVSRunning) {
		return -1;
	}
	IOLockLock(gGPULock);
	r = gDCVSRunning ? hakios_gpu_slumber_now() : -1;
	IOLockUnlock(gGPULock);
	return r;
}

/*
 * A submission (under gGPULock): a worker slowed down for slumber looks again in 50 ms, for the speed and hangs of the
 * work just woken for (negroni-dev's gpuPowerSubmitted, STANDBY-PLAN.md).
 */
static void
gpuPowerSubmitted(void)
{
	if (gDCVSSlow && gDCVSRunning && gDCVSCall != NULL) {
		uint64_t deadline;

		gDCVSSlow = false;
		clock_interval_to_deadline(50, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(gDCVSCall, deadline);
	}
}

static int
dcvsSysctl(struct sysctl_oid * oidp, __unused void * arg1, int arg2, struct sysctl_req * req)
{
	int value, error;

	if (gGPULock == NULL) {
		return ENXIO;
	}
	IOLockLock(gGPULock);
	value = hakios_gpu_dcvs_control((unsigned)arg2, 0, false);
	IOLockUnlock(gGPULock);
	error = sysctl_handle_int(oidp, &value, 0, req);
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	IOLockLock(gGPULock);
	error = hakios_gpu_dcvs_control((unsigned)arg2, value, true);
	IOLockUnlock(gGPULock);
	return error;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, gpu_speed, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, dcvsSysctl, "I",
    "gpu-dcvs: the GPU's speed now, from 1; written, a fixed one (gpu_dcvs off)");
SYSCTL_PROC(_kern_hakios, OID_AUTO, gpu_dcvs, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 1, dcvsSysctl, "I",
    "gpu-dcvs: 1 the GPU's speed follows its load, 0 it does not");
SYSCTL_PROC(_kern_hakios, OID_AUTO, gpu_max_speed, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 2, dcvsSysctl, "I",
    "gpu-dcvs: the fastest speed the load may ask for (the GPU's sensors cap it too)");

static int
dcvsStateSysctl(__unused struct sysctl_oid * oidp, __unused void * arg1, __unused int arg2, struct sysctl_req * req)
{
	char line[512] = "off (no GPU)\n";     /* (twelve speeds, each with its ms) */

	if (gGPULock != NULL) {
		IOLockLock(gGPULock);
		hakios_gpu_dcvs_line(line, sizeof(line));
		IOLockUnlock(gGPULock);
	}
	return SYSCTL_OUT(req, line, strlen(line));
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, gpu_dcvs_state, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, dcvsStateSysctl, "A",
    "gpu-dcvs: speed, cap, load, the GPU's temperatures, votes, ms at each speed");

/* gpu-ifpc (board/adreno.c): whether the GMU may collapse the 3D core between frames, and how often it has. */
static int
ifpcSysctl(struct sysctl_oid * oidp, __unused void * arg1, __unused int arg2, struct sysctl_req * req)
{
	int value, error;

	if (gGPULock == NULL) {
		return ENXIO;
	}
	IOLockLock(gGPULock);
	value = hakios_gpu_ifpc_control(0, false);
	IOLockUnlock(gGPULock);
	error = sysctl_handle_int(oidp, &value, 0, req);
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	IOLockLock(gGPULock);
	error = hakios_gpu_ifpc_control(value, true);
	IOLockUnlock(gGPULock);
	return error;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, gpu_ifpc, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, ifpcSysctl, "I",
    "gpu-ifpc: 1 the GMU may power the 3D core down between frames, 0 it is kept up");

static int
ifpcStateSysctl(__unused struct sysctl_oid * oidp, __unused void * arg1, __unused int arg2, struct sysctl_req * req)
{
	char line[256] = "off (no GPU)\n";

	if (gGPULock != NULL) {
		IOLockLock(gGPULock);
		hakios_gpu_ifpc_line(line, sizeof(line));
		IOLockUnlock(gGPULock);
	}
	return SYSCTL_OUT(req, line, strlen(line));
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, gpu_ifpc_state, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, ifpcStateSysctl, "A",
    "gpu-ifpc: allowed, given up, collapses so far, the core's power now, wakes");

/* gpu-slumber (board/adreno.c): deeper idle collapse of the A730 after 1 s without work. */
static int
slumberSysctl(struct sysctl_oid * oidp, __unused void * arg1, __unused int arg2, struct sysctl_req * req)
{
	int value, error;

	if (gGPULock == NULL) {
		return ENXIO;
	}
	IOLockLock(gGPULock);
	value = hakios_gpu_slumber_control(0, false);
	IOLockUnlock(gGPULock);
	error = sysctl_handle_int(oidp, &value, 0, req);
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	IOLockLock(gGPULock);
	error = hakios_gpu_slumber_control(value, true);
	IOLockUnlock(gGPULock);
	return error;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, gpu_slumber, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, slumberSysctl, "I",
    "gpu-slumber: 1 deeper idle collapse after 1 s without work, 0 kept awake");

static int
slumberStateSysctl(__unused struct sysctl_oid * oidp, __unused void * arg1, __unused int arg2, struct sysctl_req * req)
{
	char line[192] = "off (no GPU)\n";

	if (gGPULock != NULL) {
		IOLockLock(gGPULock);
		hakios_gpu_slumber_line(line, sizeof(line));
		IOLockUnlock(gGPULock);
	}
	return SYSCTL_OUT(req, line, strlen(line));
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, gpu_slumber_state, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, slumberStateSysctl, "A",
    "gpu-slumber: allowed, asleep, failed, suspends, resumes, last transition us, cx_off");

static int
pagesStateSysctl(__unused struct sysctl_oid * oidp, __unused void * arg1, __unused int arg2, struct sysctl_req * req)
{
	char line[640] = "off (no GPU)\n";

	if (gGPULock != NULL) {
		IOLockLock(gGPULock);
		hakios_gpu_pages_line(line, sizeof(line));
		IOLockUnlock(gGPULock);
	}
	return SYSCTL_OUT(req, line, strlen(line));
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, gpu_pages_state, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, pagesStateSysctl, "A",
    "how the GPU's memory is entered: pages of 4K, entries of 64K, blocks of 2M, what could be more; the SMMU's read-ahead");

/* Hang recovery (board/adreno.c, gpu_recover): how often, and a hang made on purpose to test it (root). */
static int
recoverStateSysctl(__unused struct sysctl_oid * oidp, __unused void * arg1, __unused int arg2, struct sysctl_req * req)
{
	char line[192] = "off (no GPU)\n";

	if (gGPULock != NULL) {
		IOLockLock(gGPULock);
		hakios_gpu_recover_line(line, sizeof(line));
		IOLockUnlock(gGPULock);
	}
	return SYSCTL_OUT(req, line, strlen(line));
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, gpu_recover_state, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, recoverStateSysctl, "A",
    "gpu_recover: on, recoveries, of them found by the worker, failed, given up, submissions given up, last us, addresses refused");

static int
hangSysctl(struct sysctl_oid * oidp, __unused void * arg1, __unused int arg2, struct sysctl_req * req)
{
	int value = 0, error;

	error = sysctl_handle_int(oidp, &value, 0, req);
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (gGPULock == NULL) {
		return ENXIO;
	}
	IOLockLock(gGPULock);
	error = hakios_gpu_hang_test(value);
	IOLockUnlock(gGPULock);
	return error;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, gpu_hang, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, hangSysctl, "I",
    "gpu_recover: written 1 or 2, a submission the A730 never finishes; 3, a gpu-slumber that fails (to test the recovery; root)");

/* gpu-dcvs's cap by the GPU's sensors, tested (board/adreno.c hakios_gpu_temp_test(); root): millidegrees, 0 the sensors */
static int
tempTestSysctl(struct sysctl_oid * oidp, __unused void * arg1, __unused int arg2, struct sysctl_req * req)
{
	int value = 0, error;

	if (gGPULock != NULL) {
		IOLockLock(gGPULock);
		value = hakios_gpu_temp_test_value();
		IOLockUnlock(gGPULock);
	}
	error = sysctl_handle_int(oidp, &value, 0, req);
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (gGPULock == NULL) {
		return ENXIO;
	}
	IOLockLock(gGPULock);
	error = hakios_gpu_temp_test(value);
	IOLockUnlock(gGPULock);
	return error;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, gpu_temp_test, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, tempTestSysctl, "I",
    "gpu-dcvs: millidegrees both GPU sensors read as, to test the cap (0: the sensors; root)");

static inline uint32_t
pm4Parity(uint32_t v)
{
	return 0x9669 >> (0xf & (v ^ v >> 4 ^ v >> 8 ^ v >> 12 ^ v >> 16 ^ v >> 20 ^ v >> 24 ^ v >> 28)) & 1;
}

struct present_stream {
	uint32_t * words;
	uint32_t   at;
};

static void
pm4Regs(struct present_stream * st, uint32_t reg, const uint32_t * values, uint32_t count)
{
	st->words[st->at++] = 4u << 28 | count | pm4Parity(count) << 7 | reg << 8 | pm4Parity(reg) << 27;
	for (uint32_t i = 0; i < count; i++) {
		st->words[st->at++] = values[i];
	}
}

static void
pm4Reg(struct present_stream * st, uint32_t reg, uint32_t value)
{
	pm4Regs(st, reg, &value, 1);
}

static void
pm4Packet(struct present_stream * st, uint32_t opcode, const uint32_t * values, uint32_t count)
{
	st->words[st->at++] = 7u << 28 | count | pm4Parity(count) << 15 | opcode << 16 | pm4Parity(opcode) << 23;
	for (uint32_t i = 0; i < count; i++) {
		st->words[st->at++] = values[i];
	}
}

static void
pm4Packet1(struct present_stream * st, uint32_t opcode, uint32_t value)
{
	pm4Packet(st, opcode, &value, 1);
}

/* the GPU's own clock (19.2 MHz) into memory, 64 bits */
static void
pm4Time(struct present_stream * st, uint64_t address)
{
	const uint32_t w[3] = { REG_ALWAYS_ON_COUNTER | 2u << 18 | 1u << 30, (uint32_t) address, (uint32_t) (address >> 32) };

	pm4Packet(st, PM4_REG_TO_MEM, w, 3);
}

/* Pages of physical memory, or of a descriptor, into the GPU's address space. With the lock held; 0: no room. */
static uint64_t
presentMapMemory(IOMemoryDescriptor * memory, uint64_t from, uint64_t phys, uint64_t size, bool readOnly)
{
	IOByteCount piece = (IOByteCount) size;
	const uint64_t first = memory != NULL ? memory->getPhysicalSegment(from, &piece, kIOMemoryMapperNone) : phys;
	uint64_t address = hakios_gpu_address(size, first, piece);
	bool mapped = address != 0;

	for (uint64_t offset = 0; offset < size && mapped; offset += 4096) {
		addr64_t page = phys + offset;

		if (memory != NULL) {
			IOByteCount length = 0;

			page = memory->getPhysicalSegment(from + offset, &length, kIOMemoryMapperNone);
		}
		mapped = page != 0 && hakios_gpu_map(address + offset, page, readOnly, false);
	}
	if (address == 0) {
		return 0;
	}
	hakios_gpu_mapped(address, size);
	if (!mapped) {
		hakios_gpu_unmap(address, size);
		hakios_gpu_address_free(address, size);
		return 0;
	}
	return address;
}

static void
presentUnmap(struct present_map * m)
{
	hakios_gpu_unmap(m->address, m->size);
	hakios_gpu_address_free(m->address, m->size);
	MiniIOSurfaceDrop(m->surface);
	bzero(m, sizeof(*m));
}

/* With the lock held: the command memory in the GPU's address space, once. */
static bool
presentSetUp(void)
{
	uint64_t chip = 0;
	uint64_t size = (uint64_t) PRESENT_SLOTS * PRESENT_SLOT_WORDS * 4;

	if (gPresent.tried) {
		return gPresent.ready;
	}
	gPresent.tried = true;
	if (!hakios_gpu_parameter(0x03, &chip) || (chip >> 24 & 0xff) != 7) {
		IOLog("HakiosGPU: fb_gpu: the GPU (chip %#llx) is not an A7XX: the processor puts frames on the panel\n", chip & 0xffffffff);
		gPresentState = 2;
		return false;
	}
	gPresent.commands = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut | kIOMapWriteCombineCache,
	    (vm_size_t) size, PAGE_SIZE);
	if (gPresent.commands == NULL) {
		IOLog("HakiosGPU: fb_gpu: no memory for the commands\n");
		gPresentState = 3;
		return false;
	}
	gPresent.commandAddress = presentMapMemory(gPresent.commands, 0, 0, size, false);     /* (the GPU writes its times there) */
	if (gPresent.commandAddress == 0) {
		IOLog("HakiosGPU: fb_gpu: the commands cannot be entered into the GPU's address space\n");
		gPresentState = 4;
		return false;
	}
	gPresent.ready = true;
	gPresentState = 1;
	return true;
}

/*
 * With the lock held: memory frames are put into (the panel's, or one of fb_flip's buffers: PANELPHYS, rows of
 * PANELROWBYTES) in the GPU's address space, once each, and the GPU's own copy of it when its rows are not a multiple of 64
 * bytes; gPresent.panelAddress is then its GPU address. False when it cannot be.
 */
static bool
presentTarget(uint64_t panelPhys, uint32_t panelRowBytes, uint32_t panelWidth, uint32_t panelHeight)
{
	uint64_t panelSize = round_page_64((uint64_t) panelRowBytes * panelHeight);
	unsigned free = PRESENT_TARGETS;

	for (unsigned i = 0; i < PRESENT_TARGETS; i++) {
		if (gPresent.targets[i].phys == panelPhys && gPresent.targets[i].size >= panelSize) {
			gPresent.panelAddress = gPresent.targets[i].address;
			return true;
		}
		free = gPresent.targets[i].phys == 0 && free == PRESENT_TARGETS ? i : free;
	}
	if (free == PRESENT_TARGETS) {
		return false;
	}
	/* rows the 2D engine cannot write one by one: two at a time (see above), from a copy of the GPU's own */
	if ((panelRowBytes & 63) != 0 && gPresent.staging == NULL) {
		uint64_t stagingSize;

		if ((panelRowBytes & 3) != 0 || ((2 * panelRowBytes) & 63) != 0 || panelRowBytes / 4 + panelWidth > 16384) {
			IOLog("HakiosGPU: fb_gpu: the panel's rows of %u bytes cannot be written by the 2D engine\n", panelRowBytes);
			gPresentState = 5;
			return false;
		}
		gPresent.stagingPitch = (panelWidth * 4 + 63) & ~63u;
		stagingSize = round_page_64((uint64_t) gPresent.stagingPitch * panelHeight);
		gPresent.staging = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut | kIOMapWriteCombineCache,
		    (vm_size_t) stagingSize, PAGE_SIZE);
		if (gPresent.staging == NULL || (gPresent.stagingAddress = presentMapMemory(gPresent.staging, 0, 0, stagingSize, false)) == 0) {
			IOLog("HakiosGPU: fb_gpu: no memory for the GPU's copy of the panel (%llu bytes)\n", stagingSize);
			OSSafeReleaseNULL(gPresent.staging);
			gPresentState = 3;
			return false;
		}
	}
	if ((panelRowBytes & 63) != 0 && (gPresent.stagingPitch < panelWidth * 4 ||
	    (uint64_t) gPresent.stagingPitch * panelHeight > gPresent.staging->getLength())) {
		return false;
	}
	uint64_t address = presentMapMemory(NULL, 0, panelPhys, panelSize, false);

	if (address == 0) {
		IOLog("HakiosGPU: fb_gpu: the memory at %#llx (%llu bytes) cannot be entered into the GPU's address space\n", panelPhys,
		    panelSize);
		gPresentState = 4;
		return false;
	}
	gPresent.targets[free].phys = panelPhys;
	gPresent.targets[free].size = panelSize;
	gPresent.targets[free].address = address;
	gPresent.panelAddress = address;
	IOLog("HakiosGPU: fb_gpu: frames go to %#llx (%llu bytes, rows of %u) by the GPU's 2D engine, at %#llx%s\n", panelPhys,
	    panelSize, panelRowBytes, address, (panelRowBytes & 63) ? ", by a copy of the GPU's own with rows of 64-byte units" : "");
	return true;
}

/*
 * MEMORY of the kernel's own, its pages wherever they are, as a target of MiniIOSurfacePresent(), which names it by its first
 * page's address (returned; 0: it cannot be one). Once each.
 */
uint64_t
MiniIOSurfacePresentMemory(IOMemoryDescriptor * memory)
{
	const uint64_t first = memory->getPhysicalSegment(0, NULL, kIOMemoryMapperNone), size = round_page_64(memory->getLength());
	unsigned at = PRESENT_TARGETS;

	if (gGPULock == NULL || first == 0) {
		return 0;
	}
	IOLockLock(gGPULock);
	for (unsigned i = 0; i < PRESENT_TARGETS; i++) {
		if (gPresent.targets[i].phys == first && gPresent.targets[i].size == size) {
			IOLockUnlock(gGPULock);
			return first;
		}
		at = gPresent.targets[i].phys == 0 && at == PRESENT_TARGETS ? i : at;
	}
	uint64_t address = at != PRESENT_TARGETS && hakios_gpu_ready() && presentSetUp() ? presentMapMemory(memory, 0, 0, size, false) : 0;

	if (address != 0) {
		gPresent.targets[at].phys = first;
		gPresent.targets[at].size = size;
		gPresent.targets[at].address = address;
	}
	IOLockUnlock(gGPULock);
	return address != 0 ? first : 0;
}

/*
 * One blit of the 2D engine, 32-bit pixels as they are (bilinear when the two rectangles differ in size): from a
 * rectangle of SW x SH pixels at SX, SY of memory at SRC (rows SPITCH bytes apart, W x H of them there) to one of DW x DH
 * at DX, DY of memory at DST (DPITCH). HALF: the source's are four half floats, red first, 0 to 1 of them made BGRA's
 * bytes. FLAGPITCH: the source is compressed (scanout_ubwc.h), its flag data at FLAGS, its pixels red first whatever the
 * surface says. arcturus-engine's encodeCopy(), the registers in its order.
 */
static void
pm4Blit(struct present_stream * st, uint64_t src, uint32_t spitch, uint32_t w, uint32_t h, uint32_t sx, uint32_t sy, uint32_t sw,
    uint32_t sh, uint64_t dst, uint32_t dpitch, uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh, bool half = false,
    uint64_t flags = 0, uint32_t flagPitch = 0)
{
	bool scaled = sw != dw || sh != dh;
	const uint32_t rect[6] = {
		sx << 8, (sx + sw - 1) << 8, sy << 8, (sy + sh - 1) << 8,
		dx | dy << 16, (dx + dw - 1) | (dy + dh - 1) << 16,
	};
	const uint32_t source[5] = {
		(half ? R2D_FMT_HALF4 : R2D_FMT_8888) | R2D_SRC_UNK20_UNK22 | (scaled ? R2D_SRC_FILTER : 0) |
		    (flagPitch != 0 ? R2D_SRC_UBWC : 0), w | h << 15, (uint32_t) src, (uint32_t) (src >> 32),
		(spitch >> 6) << 9,
	};
	const uint32_t destination[4] = { R2D_FMT_8888 | (half || flagPitch != 0 ? R2D_SWAP_BGRA : 0), (uint32_t) dst,
		                          (uint32_t) (dst >> 32), dpitch >> 6 };
	const uint32_t none[3] = { 0, 0, 0 };
	const uint32_t packed[3] = { (uint32_t) flags, (uint32_t) (flags >> 32), flagPitch >> 6 };

	pm4Regs(st, R2D_GRAS_SRC_TL_X, rect, 6);
	pm4Regs(st, R2D_SP_SRC_INFO_A7XX, source, 5);
	pm4Regs(st, R2D_SP_SRC_FLAGS_A7XX, packed, 3);
	pm4Regs(st, R2D_RB_DST_INFO, destination, 4);
	pm4Regs(st, R2D_RB_DST_FLAGS, none, 3);
	pm4Packet1(st, PM4_BLIT, PM4_BLIT_OP_SCALE);
}

/* what the 2D engine wrote, in memory for the next to read: the colour cache cleaned, the GPU's caches invalidated */
static void
pm4BlitBarrier(struct present_stream * st)
{
	pm4Packet1(st, PM4_EVENT_WRITE7, EV7_CCU_CLEAN_COLOR);
	pm4Packet(st, PM4_WAIT_FOR_IDLE, NULL, 0);
	pm4Packet1(st, PM4_EVENT_WRITE7, EV7_CCU_INVALIDATE_COLOR);
	pm4Packet1(st, PM4_EVENT_WRITE7, EV7_CACHE_INVALIDATE);
	pm4Packet(st, PM4_WAIT_FOR_IDLE, NULL, 0);
}

/*
 * fb_video's test hole: a rectangle of memory at DST (rows DPITCH apart) made transparent black by the 2D engine's solid
 * colour (turnip's r2d_clear: SOLID_COLOR in both BLIT_CNTLs, the colour in RB_2D_SRC_SOLID_C0..C3), then the BLIT_CNTLs
 * back as pm4Blit() wants them.
 */
static void
pm4Clear(struct present_stream * st, uint64_t dst, uint32_t dpitch, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
	const uint32_t rect[6] = {
		x << 8, (x + w - 1) << 8, y << 8, (y + h - 1) << 8, x | y << 16, (x + w - 1) | (y + h - 1) << 16,
	};
	const uint32_t destination[4] = { R2D_FMT_8888, (uint32_t) dst, (uint32_t) (dst >> 32), dpitch >> 6 };
	const uint32_t none[4] = { 0, 0, 0, 0 };

	pm4Reg(st, R2D_RB_BLIT_CNTL, R2D_BLIT_CNTL | R2D_SOLID_COLOR);
	pm4Reg(st, R2D_GRAS_BLIT_CNTL, R2D_BLIT_CNTL | R2D_SOLID_COLOR);
	pm4Regs(st, R2D_RB_SRC_SOLID_C0, none, 4);
	pm4Regs(st, R2D_GRAS_SRC_TL_X, rect, 6);
	pm4Regs(st, R2D_RB_DST_INFO, destination, 4);
	pm4Regs(st, R2D_RB_DST_FLAGS, none, 3);
	pm4Packet1(st, PM4_BLIT, PM4_BLIT_OP_SCALE);
	pm4Reg(st, R2D_RB_BLIT_CNTL, R2D_BLIT_CNTL);
	pm4Reg(st, R2D_GRAS_BLIT_CNTL, R2D_BLIT_CNTL);
}

/*
 * fb_video: a two-plane surface's planes into the display controller's memory as they are (rows of 4-byte pixels,
 * unscaled: the bytes copied). With the lock held; false: what the 2D engine cannot copy so (the processors draw the
 * frame). GPU is where the surface's pixels (pixels()) are in the GPU's address space.
 */
static bool
presentVideoPlanes(struct present_stream * st, const struct MiniIOSurfacePresentVideo * v, uint64_t gpu)
{
	MiniIOSurface * s = v->surface;
	const uint64_t dst[2] = { v->lumaPhys, v->chromaPhys };
	const uint32_t pitch[2] = { v->lumaPitch, v->chromaPitch };

	if ((!v->rgb && s->info.planeCount != 2) || v->regionSize == 0 || (v->regionPhys & 0xfff) || (v->regionSize & 0xfff)) {
		return false;
	}
	if (gPresent.video.phys != v->regionPhys || gPresent.video.size != v->regionSize) {
		if (gPresent.video.address != 0) {
			hakios_gpu_unmap(gPresent.video.address, gPresent.video.size);
			hakios_gpu_address_free(gPresent.video.address, gPresent.video.size);
			gPresent.video.address = 0;
		}
		gPresent.video.address = presentMapMemory(NULL, 0, v->regionPhys, v->regionSize, false);
		if (gPresent.video.address == 0) {
			return false;
		}
		gPresent.video.phys = v->regionPhys;
		gPresent.video.size = v->regionSize;
		IOLog("HakiosGPU: fb_video: the display controller's video memory %#llx (%llu bytes) at %#llx\n", v->regionPhys,
		    v->regionSize, gPresent.video.address);
	}
	if (v->rgb) {
		/*
		 * An underlay (a program's own Metal surface under the frame): its rectangle as it is, for the controller's
		 * scaler. Drawn by the GPU, so nothing of a processor's to put in memory first.
		 */
		const bool half = s->info.pixelFormat == 'RGhA' && s->info.bytesPerElement == 8;

		if ((s->info.bytesPerElement != 4 && !half) || s->info.planeCount != 0 || v->sw == 0 || v->sh == 0 || v->sw > 8192 ||
		    v->sh > 8192 || v->sx + v->sw > s->info.width || v->sy + v->sh > s->info.height || (v->lumaPitch & 63) ||
		    v->sw * 4 > v->lumaPitch || v->lumaPhys < v->regionPhys ||
		    v->lumaPhys + (uint64_t) v->lumaPitch * v->sh > v->regionPhys + v->regionSize) {
			return false;
		}
		pm4Blit(st, gpu, s->info.bytesPerRow, s->info.width, s->info.height, v->sx, v->sy, v->sw, v->sh,
		    gPresent.video.address + (v->lumaPhys - v->regionPhys), v->lumaPitch, 0, 0, v->sw, v->sh, half);
		return true;
	}
	for (unsigned p = 0; p < 2; p++) {
		const struct minisurf_plane * plane = &s->planes[p];
		uint32_t w = (plane->width * (p == 0 ? 1u : 2u) + 3) / 4;
		uint64_t at = (uint64_t) s->info.offset + plane->offset;

		if (plane->width == 0 || plane->height == 0 || plane->width > 8192 || plane->height > 8192 ||
		    (plane->bytesPerRow & 63) || (at & 63) || (pitch[p] & 63) || w * 4 > plane->bytesPerRow || w * 4 > pitch[p] ||
		    !s->holds(plane->offset + (uint64_t) (plane->height - 1) * plane->bytesPerRow, (uint64_t) w * 4) ||
		    dst[p] < v->regionPhys || dst[p] + (uint64_t) pitch[p] * plane->height > v->regionPhys + v->regionSize) {
			return false;
		}
	}
	for (unsigned p = 0; p < 2; p++) {
		const struct minisurf_plane * plane = &s->planes[p];
		uint32_t w = (plane->width * (p == 0 ? 1u : 2u) + 3) / 4;

		/* (a video is decoded by the processors: what they wrote, in memory for the GPU to read) */
		hakios_gpu_to_memory(s->pixels() + plane->offset, (uint64_t) plane->bytesPerRow * plane->height);
		pm4Blit(st, gpu + plane->offset, plane->bytesPerRow, w, plane->height, 0, 0, w, plane->height,
		    gPresent.video.address + (dst[p] - v->regionPhys), pitch[p], 0, 0, w, plane->height);
	}
	return true;
}

/*
 * A rectangle of the GPU's copy onto the panel, unscaled, by rows of two (see above): rows Y.. of the copy (pitch CP) at
 * the same place on the panel (pitch PP, not a multiple of 64 bytes, twice it is).
 */
static void
pm4PanelRows(struct present_stream * st, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t panelRowBytes, uint32_t panelHeight)
{
	const uint32_t cp = gPresent.stagingPitch, pp = panelRowBytes;

	for (uint32_t odd = 0; odd < 2; odd++) {
		uint32_t first = (y & 1) == odd ? y : y + 1;            /* the first row of this kind */
		uint32_t rows = first < y + h ? (y + h - first + 1) / 2 : 0;

		if (rows == 0 || first >= panelHeight) {
			continue;
		}
		/* the copy's rows FIRST, FIRST + 2, ...: from its row FIRST on, every other; the panel's: their pair's half */
		pm4Blit(st, gPresent.stagingAddress + (uint64_t) first * cp, 2 * cp, x + w, rows, x, 0, w, rows,
		    gPresent.panelAddress + (uint64_t) (first - odd) * pp, 2 * pp, odd * (pp / 4) + x, 0, w, rows);
	}
}

/* With the lock held: a surface's GPU address (its pixels' first byte), its mapping made or found; 0: none to be had. */
static uint64_t
presentSurface(MiniIOSurface * s, uint64_t now)
{
	struct present_map * m = NULL, * oldest = NULL;
	uint64_t idle, size;

	nanoseconds_to_absolutetime((uint64_t) PRESENT_IDLE_MS * NSEC_PER_MSEC, &idle);
	for (unsigned i = 0; i < PRESENT_MAPS; i++) {
		struct present_map * k = &gPresent.maps[i];

		if (k->surface == s) {
			m = k;
		} else if (k->surface != NULL && now - k->used > idle && hakios_gpu_done(k->fence)) {
			presentUnmap(k);            /* (not shown for a while: its memory is not held for nothing) */
		}
	}
	if (m != NULL) {
		m->used = now;
		return m->address + s->info.offset;
	}
	/* (memory of a program's own with a surface made around it, or a piece of another surface's: not entered here) */
	if (s->client != NULL || s->parent != NULL) {
		return 0;
	}
	for (unsigned i = 0; i < PRESENT_MAPS && m == NULL; i++) {
		struct present_map * k = &gPresent.maps[i];

		if (k->surface == NULL) {
			m = k;
		} else if (oldest == NULL || k->used < oldest->used) {
			oldest = k;
		}
	}
	if (m == NULL) {
		if (!gpuWait(oldest->fence, PRESENT_WAIT_MS)) {
			return 0;
		}
		presentUnmap(oldest);
		m = oldest;
	}
	/* the pixels, from the page after the surface's shared state on (as surfaceBuffer() enters them) */
	size = round_page_64(s->info.allocSize);
	if (size == 0 || size > GPU_BUFFER_MAX) {
		return 0;
	}
	m->address = presentMapMemory(s->memory, PAGE_SIZE, 0, size, true);
	if (m->address == 0) {
		return 0;
	}
	MiniIOSurface * held = MiniIOSurfaceCopy(s->sid);

	if (held != s) {
		/* (the surface is going: not held, not entered) */
		if (held != NULL) {
			MiniIOSurfaceDrop(held);
		}
		hakios_gpu_unmap(m->address, size);
		hakios_gpu_address_free(m->address, size);
		m->address = 0;
		return 0;
	}
	m->surface = s;
	m->size = size;
	m->fence = 0;
	m->used = now;
	gPresent.mapped++;
	return m->address + s->info.offset;
}

uint32_t
MiniIOSurfacePresent(const struct MiniIOSurfacePresentLayer * layers, unsigned count, uint64_t panelPhys, uint32_t panelRowBytes,
    uint32_t panelWidth, uint32_t panelHeight, const struct MiniIOSurfacePresentVideo * video, bool black)
{
	uint64_t began = mach_absolute_time(), sources[4], videoSource = 0;
	uint32_t fence = 0, words;
	static uint32_t said;

	/* (why not, for kern.hakios.fb_gpu_state while nothing has been set up: 10 the arguments, 11 no GPU, 12 the GPU reported) */
	/* A directly scanned foreground needs only the underlay copy. */
	if (gGPULock == NULL || (count == 0 && !black && video == NULL) || count > 4 || panelPhys == 0 ||
	    (panelPhys & 63)) {
		gPresentState = gPresentState == 0 ? 10 : gPresentState;
		return 0;
	}
	IOLockLock(gGPULock);
	if (!hakios_gpu_ready() || gGPUReported) {
		gPresentState = gPresentState == 0 ? (gGPUReported ? 12 : 11) : gPresentState;
		IOLockUnlock(gGPULock);
		return 0;
	}
	if (!presentSetUp() || !presentTarget(panelPhys, panelRowBytes, panelWidth, panelHeight)) {
		IOLockUnlock(gGPULock);
		return 0;
	}
	for (unsigned i = 0; i < count; i++) {
		const struct MiniIOSurfacePresentLayer * l = &layers[i];
		const MiniIOSurface * s = l->surface;

		/* what the 2D engine takes: 16-bit coordinates, rows a multiple of 64 bytes, 64-byte-aligned pixels */
		if (l->sw == 0 || l->sh == 0 || l->dw == 0 || l->dh == 0 || l->dx + l->dw > panelWidth || l->dy + l->dh > panelHeight ||
		    s->info.width > 16384 || s->info.height > 16384 || (s->info.bytesPerRow & 63) || (s->info.offset & 63) ||
		    (sources[i] = presentSurface(l->surface, began)) == 0) {
			if (said++ < 8) {
				IOLog("HakiosGPU: fb_gpu: layer %u (surface %u, %ux%u, %u bytes a row, at %u) is drawn by the processor\n", i,
				    s->sid, s->info.width, s->info.height, s->info.bytesPerRow, s->info.offset);
			}
			IOLockUnlock(gGPULock);
			return 0;
		}
	}
	/* fb_video: the video's surface in the GPU's address space too (frames that go to a buffer of fb_flip's only) */
	if (video != NULL && (video->surface == NULL || (panelRowBytes & 63) ||
	    (videoSource = presentSurface(video->surface, began)) == 0)) {
		if (said++ < 8) {
			IOLog("HakiosGPU: fb_video: surface %u cannot be read by the GPU: the frame is drawn by the processor\n",
			    video->surface != NULL ? video->surface->sid : 0);
		}
		IOLockUnlock(gGPULock);
		return 0;
	}
	/* the slot: the GPU done with what was in it before */
	unsigned slot = gPresent.next % PRESENT_SLOTS;

	if (gPresent.slotFence[slot] != 0 && !gpuWait(gPresent.slotFence[slot], PRESENT_WAIT_MS)) {
		IOLockUnlock(gGPULock);
		return 0;
	}
	uint32_t * base = (uint32_t *) gPresent.commands->getBytesNoCopy() + slot * PRESENT_SLOT_WORDS;
	uint64_t address = gPresent.commandAddress + (uint64_t) slot * PRESENT_SLOT_WORDS * 4;
	uint64_t times = address + (PRESENT_SLOT_WORDS - 4) * 4;
	volatile uint64_t * timesCpu = (volatile uint64_t *) (base + PRESENT_SLOT_WORDS - 4);
	struct present_stream st = { base, 0 };

	/* (what the GPU measured of the slot's last present) */
	if (gPresent.slotFence[slot] != 0 && timesCpu[1] > timesCpu[0]) {
		gPresent.gpuTicks += timesCpu[1] - timesCpu[0];
		gPresent.timed++;
	}
	timesCpu[0] = timesCpu[1] = 0;
	/* turnip's tu6_init_hw (A7XX) and r2d_setup: the BR thread, the colour cache and the GPU's caches invalidated */
	pm4Packet1(&st, PM4_THREAD_CONTROL, PM4_THREAD_BR | PM4_CONCURRENT_BIN_DISABLE);
	pm4Time(&st, times);
	pm4Packet1(&st, PM4_EVENT_WRITE7, EV7_CCU_INVALIDATE_COLOR);
	pm4Packet1(&st, PM4_EVENT_WRITE7, EV7_CACHE_INVALIDATE);
	pm4Packet(&st, PM4_WAIT_FOR_IDLE, NULL, 0);
	pm4Packet1(&st, PM4_SET_MARKER, PM4_RM6_DIRECT_RENDER);
	pm4Reg(&st, R2D_RB_UNKNOWN_8C01, 0);
	pm4Reg(&st, R2D_RB_BLIT_CNTL, R2D_BLIT_CNTL);
	pm4Reg(&st, R2D_GRAS_BLIT_CNTL, R2D_BLIT_CNTL);
	pm4Reg(&st, R2D_SP_DST_FORMAT_A7XX, R2D_FMT_8888 << 3 | 0xfu << 12);
	/*
	 * (TPL1_2D_SRC_CNTL, which turnip writes TYPE 2D for an image's blit, is left as it is: arcturus-engine's 2D copies on
	 * this A730 never write it, and Metal's next submission is not to find it changed. If the picture comes out wrong,
	 * boot-arg fb_gpu=2 writes it.)
	 */
	if (gGPUPresentMode == 2) {
		pm4Reg(&st, R2D_TPL1_SRC_CNTL_A7XX, R2D_TEX_2D);
	}
	/* each layer scaled into the GPU's copy of the panel, or into the panel itself when its rows allow */
	bool staged = (panelRowBytes & 63) != 0;
	uint64_t target = staged ? gPresent.stagingAddress : gPresent.panelAddress;
	uint32_t targetPitch = staged ? gPresent.stagingPitch : panelRowBytes;

	if (black) {
		pm4Clear(&st, target, targetPitch, 0, 0, panelWidth, panelHeight);
		pm4BlitBarrier(&st);            /* (the layers' blits over the cleared target, not under it) */
	}
	for (unsigned i = 0; i < count; i++) {
		const struct MiniIOSurfacePresentLayer * l = &layers[i];
		const MiniIOSurface * s = l->surface;

		pm4Blit(&st, sources[i] + s->ubwcData, s->ubwcPitch != 0 ? s->ubwcPitch : s->info.bytesPerRow, s->info.width,
		    s->info.height, l->sx, l->sy, l->sw, l->sh, target, targetPitch, l->dx, l->dy, l->dw, l->dh, false, sources[i],
		    s->ubwcFlagPitch);
	}
	/* fb_video: the test's hole over the video, and the video's planes for the display controller */
	if (video != NULL) {
		if (video->hole && video->hw != 0 && video->hh != 0 && video->hx + video->hw <= panelWidth &&
		    video->hy + video->hh <= panelHeight) {
			pm4BlitBarrier(&st);
			pm4Clear(&st, target, targetPitch, video->hx, video->hy, video->hw, video->hh);
		}
		if (!presentVideoPlanes(&st, video, videoSource)) {
			if (said++ < 8) {
				IOLog("HakiosGPU: fb_video: the planes of surface %u cannot be copied by the 2D engine: the frame is "
				    "drawn by the processor\n", video->surface->sid);
			}
			IOLockUnlock(gGPULock);
			return 0;
		}
	}
	pm4BlitBarrier(&st);
	/* ... and from the copy onto the panel, each layer's rectangle, by rows of two */
	if (staged && black) {
		pm4PanelRows(&st, 0, 0, panelWidth, panelHeight, panelRowBytes, panelHeight);
		pm4BlitBarrier(&st);
	} else if (staged) {
		for (unsigned i = 0; i < count; i++) {
			pm4PanelRows(&st, layers[i].dx, layers[i].dy, layers[i].dw, layers[i].dh, panelRowBytes, panelHeight);
		}
		pm4BlitBarrier(&st);
	}
	pm4Time(&st, times + 8);
	words = st.at;
	if (words > PRESENT_SLOT_WORDS - 4) {
		panic("HakiosGPU: fb_gpu: %u words of commands in a slot of %u", words, PRESENT_SLOT_WORDS - 4);
	}
	hakios_gpu_to_memory(NULL, 0);          /* (what was written is in memory: a barrier) */
	fence = hakios_gpu_submit(&address, &words, 1);
	gpuPowerSubmitted();
	if (fence == 0) {
		if (!gGPUReported) {
			hakios_gpu_report("the ring is full (fb_gpu)");
			gGPUReported = !hakios_gpu_recover();   /* (this frame is lost either way; the next is the GPU's again) */
		}
		IOLockUnlock(gGPULock);
		return 0;
	}
	gPresent.slotFence[slot] = fence;
	gPresent.next++;
	for (unsigned i = 0; i < count + (video != NULL ? 1u : 0u); i++) {
		MiniIOSurface * shown = i < count ? layers[i].surface : video->surface;

		for (unsigned k = 0; k < PRESENT_MAPS; k++) {
			if (gPresent.maps[k].surface == shown) {
				gPresent.maps[k].fence = fence;
			}
		}
	}
	if (gpu_log) {
		hakios_tl("tl: P %u: %u layers, %u words\n", fence, count, words);
	}
	gPresent.presents++;
	gPresentTotal++;
	gPresent.submitting += mach_absolute_time() - began;
	IOLockUnlock(gGPULock);
	return fence;
}

bool
MiniIOSurfacePresentDone(uint32_t fence, uint64_t milliseconds)
{
	bool done = true;

	if (fence != 0 && gGPULock != NULL) {
		IOLockLock(gGPULock);
		done = !hakios_gpu_ready() || gpuWait(fence, milliseconds);
		IOLockUnlock(gGPULock);
	}
	return done;
}

void
MiniIOSurfacePresentCost(uint32_t * presents, uint64_t * submitting, uint64_t * gpu, uint32_t * timed, uint32_t * mapped)
{
	uint64_t ns;

	if (gGPULock == NULL) {
		*presents = *timed = *mapped = 0;
		*submitting = *gpu = 0;
		return;
	}
	IOLockLock(gGPULock);
	absolutetime_to_nanoseconds(gPresent.submitting, &ns);
	*presents = gPresent.presents;
	*submitting = gPresent.presents ? ns / NSEC_PER_USEC / gPresent.presents : 0;
	*timed = gPresent.timed;
	*gpu = gPresent.timed ? gPresent.gpuTicks * 10 / 192 / gPresent.timed : 0;
	*mapped = gPresent.mapped;
	gPresent.presents = gPresent.mapped = gPresent.timed = 0;
	gPresent.submitting = gPresent.gpuTicks = 0;
	IOLockUnlock(gGPULock);
}
/*
 * Boot-arg touch_lat=1: a line for every wait of a program's for the GPU that took a millisecond or
 * more ("tl: f KIND US at US"), for telling apart what holds a frame up (tools/frames.py).
 */
static TUNABLE(uint32_t, gWaitLines, "touch_lat", 0);

static void
slowWait(const char * kind, uint64_t began)
{
	uint64_t now = mach_absolute_time(), ns, at;

	if (!gWaitLines) {
		return;
	}
	absolutetime_to_nanoseconds(now - began, &ns);
	if (ns >= NSEC_PER_MSEC) {
		absolutetime_to_nanoseconds(now, &at);
		hakios_tl("tl: f %s %llu at %llu\n", kind, ns / 1000, at / 1000);
	}
}

/* How long from now a time of msm's is, in milliseconds; 0: now or past. */
static uint64_t
millisecondsUntil(const struct msm_timespec * when)
{
	uint64_t now;
	int64_t left, end;

	absolutetime_to_nanoseconds(mach_continuous_time(), &now);
	/* the seconds are the caller's: a number too big to be nanoseconds is a time far ahead (or far behind), not a wrapped one */
	if (__builtin_mul_overflow(when->seconds, (int64_t) NSEC_PER_SEC, &end) || __builtin_add_overflow(end, when->nanoseconds, &end)) {
		return when->seconds > 0 && when->nanoseconds >= 0 ? GPU_PATIENCE_MS : 0;
	}
	if (end <= 0) {
		return 0;                       /* (the clock's reading is never negative: this is past) */
	}
	left = end - (int64_t) now;
	if (left <= 0) {
		return 0;
	}
	return (uint64_t) left / NSEC_PER_MSEC > GPU_PATIENCE_MS ? GPU_PATIENCE_MS : (uint64_t) left / NSEC_PER_MSEC;
}

/*
 * A wait that was to end at a time that had passed when it was asked for, and the GPU was not
 * done: whoever asked goes on as if it were (a picture is shown half drawn). That is what comes
 * of a caller whose clock is not this one, so the first few are told.
 */
static void
waitOver(const struct msm_timespec * when, uint32_t fence)
{
	static uint32_t told;
	uint64_t now;

	gGPUStat.over++;
	if (told < 4) {
		told++;
		absolutetime_to_nanoseconds(mach_continuous_time(), &now);
		IOLog("HakiosGPU: a wait for submission %u, which is not done, until %lld.%09lld s, asked for at %llu.%09llu s: "
		    "over before it began\n", fence, when->seconds, when->nanoseconds, now / NSEC_PER_SEC, now % NSEC_PER_SEC);
	}
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class HakiosGPU : public IOService
{
	OSDeclareDefaultStructors(HakiosGPU);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosGPU, IOService);

bool
HakiosGPU::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "HakiosGPUUserClient");
	setName("HakiosGPU");
	registerService();
	return true;
}

void
HakiosGPUStart(void)
{
	IOService * provider = IOService::getPlatform();
	HakiosGPU * gpu;
	uint32_t cached = 0;

	gGPUCached = PE_parse_boot_argn("gpu_cached", &cached, sizeof(cached)) && cached != 0;
	(void)PE_parse_boot_argn("gpu_fair_ms", &gGPUFairMs, sizeof(gGPUFairMs));
	hakios_cputop_start();                         /* (boot-arg cputop=S: who the CPUs work for; bsd/dev/board/cputop.c) */
	gGPUFairMs = MIN(gGPUFairMs, 500u);             /* (a wait of a second is taken for a GPU that has stopped: gpuWait) */
	gGPULock = IOLockAlloc();
	if (gGPULock != NULL) {
		IOLockLock(gGPULock);
		if (hakios_gpu_power_start() && (gDCVSCall = thread_call_allocate(dcvsTick, NULL)) != NULL) {
			uint64_t deadline;

			gDCVSRunning = true;
			clock_interval_to_deadline(50, NSEC_PER_MSEC, &deadline);
			thread_call_enter_delayed(gDCVSCall, deadline);
		}
		IOLockUnlock(gGPULock);
	}
	gpu = OSTypeAlloc(HakiosGPU);
	if (gpu == NULL || provider == NULL || !gpu->init() || !gpu->attach(provider)) {
		OSSafeReleaseNULL(gpu);
		IOLog("HakiosGPU: cannot create the service\n");
		return;
	}
	if (!gpu->start(provider)) {
		gpu->detach(provider);
		IOLog("HakiosGPU: the service did not start\n");
	}
	gpu->release();
}

/* The run is ending (board/adreno.c): nobody is in the middle of anything when the GPU goes. */
void
HakiosGPUStop(void)
{
	IOLockLock(gGPULock);
	gDCVSRunning = false;
	IOLockUnlock(gGPULock);
	if (gDCVSCall != NULL) {
		thread_call_cancel_wait(gDCVSCall);     /* (without the lock: a worker that has started waits for it) */
	}
	IOLockLock(gGPULock);
	hakios_gpu_stop();
	IOLockUnlock(gGPULock);
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

struct gpu_buffer {
	IOMemoryDescriptor *            memory;         /* NULL: this handle is free */
	uint8_t *                       kernel;         /* where it is in the kernel */
	MiniIOSurface *                 surface;        /* whose memory it is, when not its own */
	bool                            client;         /* the client's own pages (no kernel view: out of the cache by their physical addresses) */
	bool                            coherent;       /* ... which the GPU reads and writes through the processors' caches: never pushed out */
	uint64_t                        address;        /* the GPU's for it */
	uint64_t                        size;
	uint32_t                        flags;
	uint32_t                        seed;           /* the surface's when it was last pushed out of the cache, */
	uint64_t                        pushed;         /* ... and when that was */
	bool                            seen;           /* by the program: mapped, and from then on written by it */
	uint32_t                        fence;          /* the last submission that names it (0: none has) */
	uint64_t                        flushSize;      /* what of it is pushed out of the cache, when not all (0: all) */
	IOMemoryMap *                   map;            /* a kHakiosHost buffer's pages in the kernel (for the cache pushes) */
	uint32_t                        flushed;        /* the submission (fFlushes) that last looked at it for the cache: once a submission */
	/*
	 * gpu_push_track: a surface of our own memory's physical pages (of PAGE_SIZE, from `kernel` on), which the pmap
	 * watches for the programs' reads and writes (submit); NULL: not watched, the rule before (by seed, `seen` and age)
	 */
	ppnum_t *                       pages;
	uint32_t                        pageCount;
};

/*
 * A buffer given back while the GPU is still at it: its memory and its place in the GPU's
 * address space are kept until the submission is done, and nobody waits for that. (A window
 * server that makes a surface for every frame gives the last frame's back while the GPU draws
 * this one: waiting there, for all the GPU had been given, cost it some five milliseconds a
 * frame.)
 */
struct gpu_left {
	IOMemoryDescriptor *            memory;
	IOMemoryMap *                   map;            /* gpu_buffer's */
	MiniIOSurface *                 surface;
	bool                            client;
	uint64_t                        address, size;
	uint32_t                        fence, flags;
};
#define GPU_LEFT                64
/*
 * ...and as many as that again, and again, up to GPU_LEFT_MOST, rather than wait: with all GPU_LEFT taken the buffer given
 * back was waited for (up to a second, gGPULock let go), and the program's thread with it -- the window server's, which
 * gives back the textures of a frame as the frame completes: an application closing for the first time (its snapshot,
 * the blur's textures) filled the 64, and its completions stopped for 700-880 ms while the GPU went on drawing, each
 * frame after it reported in a burst (setc2, 26.11). Waited for only at GPU_LEFT_MOST.
 */
#define GPU_LEFT_MOST           4096

/*
 * A buffer of the program's own given back, and done with: kept, memory and place in the GPU's
 * address space, for the next one of the same size and kind. CoreAnimation makes a new texture to
 * draw a blur into for every frame of an animation with one (Search: 1082 x 1226, 6 MB with Mesa's
 * rounding), and gives them back only later, a score at a time; Mesa keeps what is given back for
 * a second and then lets it go. Each made afresh here took 2 to 3.5 ms of the window server's frame
 * (memory got, cleared, made write-combined, and entered page by page into the GPU's address
 * space). A buffer kept is given again as it is, not cleared: it was the same program's (Mesa's own
 * cache gives buffers back the same way). At most GPU_KEPT_BYTES are kept (the one kept longest
 * makes way), none for longer than GPU_KEPT_SECONDS. rc.jobs.fps, Search: 8 such textures made
 * slowly instead of 77, the window server's frames drawn in 6.8 ms instead of 9.3-10 (median).
 */
struct gpu_kept {
	IOMemoryDescriptor *            memory;         /* NULL: this place is free */
	uint8_t *                       kernel;
	uint64_t                        address, size, since;
	uint32_t                        flags;
};
#define GPU_KEPT                48
#define GPU_KEPT_BYTES          (160ull << 20)
#define GPU_KEPT_SECONDS        60              /* a buffer not asked for again in so long is let go */
#define GPU_KEEP_FROM           (256u << 10)    /* bytes: smaller ones are not worth it */
/* boot-arg gpu_new_bzero=1: gemNew zeroes a new buffer again through a passing kernel mapping (the path before) */
static TUNABLE(uint32_t, gGPUNewBzero, "gpu_new_bzero", 0);
static TUNABLE(uint32_t, gGPUKeep, "gpu_keep", 1);      /* boot-arg gpu_keep=0 (a test): none kept; gpu_keep=2: kept ones cleared when given again */

class HakiosGPUUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(HakiosGPUUserClient);

	task_t                  fTask;
	struct gpu_buffer *     fBuffers;               /* handle n is fBuffers[n - 1] */
	bool                    fClosed;                /* clientClose() gives everything back: nothing more is made (under gGPULock) */
	uint32_t                fNextQueue;
	uint32_t                fNextBuffer;            /* where the search for a free handle starts: one given back is not the next given */
	uint32_t                fBufferCount;
	uint64_t                fBufferBytes;
	uint32_t                fSubmits;
	uint32_t                fFlushes;               /* submissions that pushed buffers out of the cache (gpu_buffer.flushed; never 0) */
	uint32_t                fStrangers;             /* requests that named a buffer the client does not have */
	uint32_t                fLastFence;             /* this client's last submission */
	bool                    fYields;                /* ... which the next waits for (gpu_fair_ms): not the window server */
	bool                    fNoFair;                /* ... except real-time capture (cameracaptured), whose queues wait themselves */
	uint32_t                fTakes;                 /* microseconds its submissions take, of late (gpu_turn_us) */
	char                    fName[32];              /* the program's, for what the log says of a submission that hangs */
	int                     fPid;
	struct gpu_left *       fLeft;                  /* fLeftRoom of them (GPU_LEFT, grown up to GPU_LEFT_MOST) */
	uint32_t                fLeftCount, fLeftRoom;
	struct gpu_kept         fKept[GPU_KEPT];
	uint64_t                fKeptBytes;

	struct gpu_buffer * buffer(uint32_t handle);
	struct gpu_buffer * newBuffer(IOMemoryDescriptor * memory, uint64_t from, uint64_t size, uint32_t flags, uint32_t * handle,
	    uint64_t shift = 0, uint64_t length = 0, bool coherent = false);
	void freeBuffer(struct gpu_buffer * b);
	void giveBack(void);
	bool keep(IOMemoryDescriptor * memory, uint8_t * kernel, uint64_t address, uint64_t size, uint32_t flags);
	IOReturn hostBuffer(struct hakios_host * request);
	IOReturn userBuffer(struct hakios_user_memory * request);
	void dropKept(struct gpu_kept * k);
	void reap(void);
	IOReturn gemNew(struct msm_gem_new * request);
	IOReturn surfaceBuffer(struct hakios_surface * request);
	IOReturn clientSurfaceBuffer(MiniIOSurface * s, struct hakios_surface * request, uint64_t began);
	IOReturn gemInfo(struct msm_gem_info * request);
	IOReturn submit(struct msm_gem_submit * request);
	void turnWait(const struct msm_gem_submit * request, const struct msm_gem_submit_bo * bos);
	bool pushTouched(struct gpu_buffer * b, uint64_t began);
	IOReturn show(const struct hakios_show * request);

public:
	bool says(uint64_t address, const char * which);
	void memoryUse(uint64_t * own, uint64_t * surfaces, uint32_t * buffers, uint64_t * kept) const;
	const char * line(uint64_t own, uint64_t surfaces, uint32_t buffers, uint64_t kept)
	{
		static char text[96];   /* (with gGPULock held: one caller at a time) */

		snprintf(text, sizeof(text), "%6d %-20s %5u buffers, own %5llu MB, surfaces %4llu MB, kept %4llu MB", fPid, fName, buffers,
		    own >> 20, surfaces >> 20, kept >> 20);
		return text;
	}
	uint64_t trimKept(uint64_t now, uint64_t age);
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosGPUUserClient, IOUserClient);

/*
 * The clients there are, for a submission the core does not finish: whose command buffers it was in (gpuSayWhose). A
 * hang during the control centre's animation (scan2's run, 25.11) left a submission and two addresses, and nothing to
 * say which program's work it was.
 */
#define GPU_CLIENTS     64
static HakiosGPUUserClient * gGPUClients[GPU_CLIENTS];

/* With the lock held: what the client has -- its own buffers' bytes, the surfaces' it draws into, how many, what it keeps */
void
HakiosGPUUserClient::memoryUse(uint64_t * own, uint64_t * surfaces, uint32_t * buffers, uint64_t * kept) const
{
	*own = *surfaces = 0;
	*buffers = 0;
	for (uint32_t i = 0; fBuffers != NULL && i < GPU_BUFFERS; i++) {
		if (fBuffers[i].memory != NULL) {
			(*buffers)++;
			*(fBuffers[i].surface != NULL ? surfaces : own) += fBuffers[i].size;
		}
	}
	*kept = fKeptBytes;
}

/* With the lock held: the kept buffers given back longer than AGE ago let go (AGE 0: all of them); the bytes let go */
uint64_t
HakiosGPUUserClient::trimKept(uint64_t now, uint64_t age)
{
	uint64_t freed = 0;

	for (uint32_t i = 0; i < GPU_KEPT; i++) {
		if (fKept[i].memory != NULL && (age == 0 || now - fKept[i].since > age)) {
			freed += fKept[i].size;
			dropKept(&fKept[i]);
		}
	}
	return freed;
}

/*
 * The kept buffers (struct gpu_kept) were let go only when their own program asked for a buffer again: a program gone to
 * the background, or one that stopped animating, held up to GPU_KEPT_BYTES of them for good -- memory that is no
 * task's, which the memory status (jetsam) neither counts against anybody nor can take back. After a few tours of the
 * system the IOKit's wired memory had grown 620 -> 857 MB (28.11, warm2-4). Now every GPU_TRIM_EVERY seconds, those given
 * back longer than hakios_gpu_kept_seconds ago go, and all of them while the system's memory is low (memorystatus_level
 * under GPU_TRIM_LOW per cent) -- and all of them, every program's, before a buffer or a surface is refused for want of
 * memory (hakios_gpu_trim_all).
 */
#define GPU_TRIM_EVERY  5
#define GPU_TRIM_LOW    15
extern "C" uint32_t hakios_gpu_kept_seconds;    /* (board/adreno.c: sysctl kern.hakios.gpu_kept_seconds; 0: no trimming) */
extern "C" unsigned int memorystatus_level;     /* (bsd/kern/kern_memorystatus.c: the memory available, per cent) */
static thread_call_t gGPUTrimCall;
static uint64_t gGPUTrimmed;                    /* bytes let go so, for the report */

extern "C" uint64_t
hakios_gpu_trim_all(void)
{
	uint64_t freed = 0, now = mach_absolute_time();

	if (gGPULock == NULL) {
		return 0;
	}
	IOLockLock(gGPULock);
	for (unsigned i = 0; i < GPU_CLIENTS; i++) {
		if (gGPUClients[i] != NULL) {
			freed += gGPUClients[i]->trimKept(now, 0);
		}
	}
	gGPUTrimmed += freed;
	IOLockUnlock(gGPULock);
	return freed;
}

static void
gpuTrim(thread_call_param_t unused0 __unused, thread_call_param_t unused1 __unused)
{
	uint32_t seconds = hakios_gpu_kept_seconds;
	uint64_t deadline;

	if (memorystatus_level != 0 && memorystatus_level < GPU_TRIM_LOW) {
		hakios_gpu_trim_all();
	} else if (seconds != 0) {
		uint64_t now = mach_absolute_time(), age, freed = 0;

		nanoseconds_to_absolutetime((uint64_t) seconds * NSEC_PER_SEC, &age);
		IOLockLock(gGPULock);
		for (unsigned i = 0; i < GPU_CLIENTS; i++) {
			if (gGPUClients[i] != NULL) {
				freed += gGPUClients[i]->trimKept(now, age);
			}
		}
		gGPUTrimmed += freed;
		IOLockUnlock(gGPULock);
	}
	clock_interval_to_deadline(GPU_TRIM_EVERY, NSEC_PER_SEC, &deadline);
	thread_call_enter_delayed(gGPUTrimCall, deadline);
}

/*
 * What the GPU's clients hold, for sysctl kern.hakios.gpu_memory (board/adreno.c): a line a client -- its pid
 * and name, its buffers, the bytes of its own and of the surfaces it draws into, what it keeps for later --, the
 * totals, and the surfaces' (MiniIOSurfaceReport). Asked rarely: every buffer of every client is looked at.
 */
extern "C" int
hakios_gpu_memory_report(char * out, size_t room)
{
	size_t at = 0;
	uint64_t allOwn = 0, allSurfaces = 0, allKept = 0;
	uint32_t clients = 0;

	if (gGPULock == NULL || room == 0) {
		return 0;
	}
	IOLockLock(gGPULock);
	for (unsigned i = 0; i < GPU_CLIENTS; i++) {
		HakiosGPUUserClient * c = gGPUClients[i];
		uint64_t own, surfaces, kept;
		uint32_t buffers;

		if (c == NULL) {
			continue;
		}
		c->memoryUse(&own, &surfaces, &buffers, &kept);
		clients++;
		allOwn += own;
		allSurfaces += surfaces;
		allKept += kept;
		if (at < room) {
			at += (size_t) snprintf(out + at, room - at, "%s\n", c->line(own, surfaces, buffers, kept));
		}
	}
	if (at < room) {
		at += (size_t) snprintf(out + at, room - at, "gpu: %u clients, own %llu MB, surfaces %llu MB, kept %llu MB; trimmed %llu MB so far\n",
		    clients, allOwn >> 20, allSurfaces >> 20, allKept >> 20, gGPUTrimmed >> 20);
	}
	IOLockUnlock(gGPULock);
	if (at < room) {
		uint64_t count, bytes, keptBytes;

		MiniIOSurfaceReport(&count, &bytes, &keptBytes);
		at += (size_t) snprintf(out + at, room - at, "surfaces: %llu, %llu MB; %llu MB of memory kept for the next\n", count, bytes >> 20,
		    keptBytes >> 20);
		uint64_t syncs, waits, waited;
		MiniIOSurfaceLockReport(&syncs, &waits, &waited);
		if (at < room) {
			at += (size_t) snprintf(out + at, room - at, "surface locks after the GPU drew: %llu, %llu of them waited for it, %llu us in all\n",
			    syncs, waits, waited);
		}
	}
	return (int) (at < room ? at : room - 1);
}

/* With the lock held: the program whose buffer ADDRESS (the GPU's) is in, said, and whether there was one */
bool
HakiosGPUUserClient::says(uint64_t address, const char * which)
{
	for (uint32_t i = 0; fBuffers != NULL && i < GPU_BUFFERS; i++) {
		const struct gpu_buffer * b = &fBuffers[i];

		if (b->memory != NULL && address >= b->address && address < b->address + b->size) {
			hakios_tl("HakiosGPU: %s at %#llx is %s's (pid %d): its buffer %u of %llu KB, %#llx into it%s; its submissions %u, the last %u\n",
			    which, (unsigned long long) address, fName, fPid, i + 1, (unsigned long long) (b->size >> 10),
			    (unsigned long long) (address - b->address), b->surface != NULL ? ", a surface's" : "", fSubmits, fLastFence);
			return true;
		}
	}
	return false;
}

static void
gpuSayWhose(void)
{
	uint64_t ib[2] = { 0, 0 };
	static const char * const which[2] = { "the first command buffer", "the second command buffer" };

	hakios_gpu_ib(ib);
	for (unsigned k = 0; k < 2; k++) {
		bool said = false;

		/* (the kernel's own: fb_gpu's present slots, the frame put on the panel) */
		if (ib[k] != 0 && gPresent.commandAddress != 0 && ib[k] >= gPresent.commandAddress &&
		    ib[k] < gPresent.commandAddress + (uint64_t) PRESENT_SLOTS * PRESENT_SLOT_WORDS * 4) {
			hakios_tl("HakiosGPU: %s at %#llx is the kernel's: fb_gpu's present slot %u\n", which[k], (unsigned long long) ib[k],
			    (unsigned) ((ib[k] - gPresent.commandAddress) / (PRESENT_SLOT_WORDS * 4)));
			continue;
		}

		for (unsigned i = 0; i < GPU_CLIENTS && !said && ib[k] != 0; i++) {
			said = gGPUClients[i] != NULL && gGPUClients[i]->says(ib[k], which[k]);
		}
		if (!said && ib[k] != 0) {
			hakios_tl("HakiosGPU: %s at %#llx is in no client's buffers\n", which[k], (unsigned long long) ib[k]);
		}
	}
}

/* (for adreno.c's hang check, which finds a submission that never finished without any wait of ours) */
extern "C" void hakios_gpu_say_whose(void);
void
hakios_gpu_say_whose(void)
{
	gpuSayWhose();
}

bool
HakiosGPUUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	/* (held: the requests that wire its pages name it, and a request from whoever has the connection may come after it is gone) */
	fTask = owningTask;
	task_reference(fTask);
	return true;
}

bool
HakiosGPUUserClient::start(IOService * provider)
{
	if (!hakios_gpu_ready() || !IOUserClient::start(provider)) {
		return false;
	}
	fBuffers = IONewZero(struct gpu_buffer, GPU_BUFFERS);
	fLeft = IONewZero(struct gpu_left, GPU_LEFT);
	fLeftRoom = fLeft != NULL ? GPU_LEFT : 0;
	fPid = proc_selfpid();
	proc_name(fPid, fName, sizeof(fName));
	fYields = strcmp(fName, "backboardd") != 0;
	fNoFair = strcmp(fName, "cameracaptured") == 0;
	if (fBuffers != NULL) {
		bool first = false;

		IOLockLock(gGPULock);
		for (unsigned i = 0; i < GPU_CLIENTS; i++) {
			if (gGPUClients[i] == NULL) {
				gGPUClients[i] = this;
				break;
			}
		}
		if (gGPUTrimCall == NULL) {
			gGPUTrimCall = thread_call_allocate_with_options(gpuTrim, NULL, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
			first = gGPUTrimCall != NULL;
		}
		IOLockUnlock(gGPULock);
		if (first) {
			uint64_t deadline;

			clock_interval_to_deadline(GPU_TRIM_EVERY, NSEC_PER_SEC, &deadline);
			thread_call_enter_delayed(gGPUTrimCall, deadline);
		}
	}
	return fBuffers != NULL;
}

/*
 * With the lock held, and the GPU done with everything it has been given (`idle`). If it is
 * not -- it has stopped answering -- the buffer's memory stays the GPU's for good: it may yet be
 * written, and must not be somebody else's by then.
 */
void
HakiosGPUUserClient::freeBuffer(struct gpu_buffer * slot)
{
	/*
	 * gpuWait() below lets go of the lock: take the buffer out of its handle first and work on a copy, so that
	 * a second close of the same handle (or the client's closing) cannot free the same memory and address twice.
	 */
	struct gpu_buffer saved = *slot;
	struct gpu_buffer * b = &saved;

	slot->memory = NULL;
	slot->surface = NULL;
	slot->map = NULL;
	slot->client = false;
	slot->pages = NULL;
	if (b->pages != NULL) {
		IODelete(b->pages, ppnum_t, b->pageCount);
		b->pages = NULL;
	}
	fBufferCount--;
	fBufferBytes -= b->size;

	bool busy = hakios_gpu_ready() && b->fence != 0 && !hakios_gpu_done(b->fence);

	if (busy && fLeftCount == fLeftRoom) {
		reap();                                 /* (those the GPU is done with by now make room first) */
	}
	if (busy && fLeftCount == fLeftRoom && fLeftRoom < GPU_LEFT_MOST) {
		/* (more room, not a wait: GPU_LEFT_MOST. IONew with gGPULock held: a mutex, which may sleep) */
		const uint32_t room = MIN(fLeftRoom != 0 ? 2 * fLeftRoom : (uint32_t) GPU_LEFT, (uint32_t) GPU_LEFT_MOST);
		struct gpu_left * more = IONewZero(struct gpu_left, room);

		if (more != NULL) {
			if (fLeft != NULL) {
				memcpy(more, fLeft, sizeof(*fLeft) * fLeftCount);
				IODelete(fLeft, struct gpu_left, fLeftRoom);
			}
			fLeft = more;
			fLeftRoom = room;
		}
	}
	if (busy && fLeftCount == fLeftRoom) {
		busy = !gpuWait(b->fence, gpuEndMs());  /* (nowhere to keep it: this one is waited for) */
	}
	if (busy && fLeftCount < fLeftRoom) {
		struct gpu_left * left = &fLeft[fLeftCount++];

		left->memory = b->memory;
		left->map = b->map;
		left->surface = b->surface;
		left->client = b->client;
		left->address = b->address;
		left->size = b->size;
		left->fence = b->fence;
		left->flags = b->flags;
	} else {
		if (busy) {
			static uint32_t said;

			/*
			 * The GPU may still write it, its SMMU mapping is left: the pages under it are kept for good -- the buffer's own
			 * memory (for a surface made around its maker's memory that is the snapshot or the maker's pages, not the
			 * surface's state page), and the surface itself, whose going would free the snapshot and let the maker's
			 * pages go
			 */
			b->memory->retain();
			if (b->surface != NULL) {
				b->surface->retain();
			}
			if (said++ < 8) {
				IOLog("HakiosGPU: the GPU is not done with what it was given: a buffer of %llu bytes stays its own\n", b->size);
			}
		} else if (b->surface == NULL && !b->client && hakios_gpu_ready() &&
		    keep(b->memory, b->kernel, b->address, b->size, b->flags)) {
			b->memory = NULL;               /* (now the kept one's) */
		} else if (hakios_gpu_ready()) {
			if (hakios_gpu_unmap(b->address, b->size)) {
				hakios_gpu_address_free(b->address, b->size);
			} else {
				if (b->memory != NULL) b->memory->retain();    /* (the 3D core may still reach them: the pages, and the addresses, stay its own) */
			}
		}
		if (b->map != NULL) {
			b->map->release();
		}
		if (b->memory != NULL) {
			b->memory->release();
		}
		if (b->surface != NULL) {
			MiniIOSurfaceDrop(b->surface);
		}
	}
}

/* The buffers that were given back early and that the GPU is done with now: freed. With the lock held. */
void
HakiosGPUUserClient::reap(void)
{
	for (uint32_t i = 0; i < fLeftCount;) {
		struct gpu_left * left = &fLeft[i];

		if (hakios_gpu_ready() && !hakios_gpu_done(left->fence)) {
			i++;
			continue;
		}
		if (left->surface == NULL && !left->client && hakios_gpu_ready() &&
		    keep(left->memory, NULL, left->address, left->size, left->flags)) {
			left->memory = NULL;
		} else if (hakios_gpu_ready()) {
			if (hakios_gpu_unmap(left->address, left->size)) {
				hakios_gpu_address_free(left->address, left->size);
			} else {
				if (left->memory != NULL) left->memory->retain(); /* (the 3D core may still reach them: the pages, and the addresses, stay its own) */
			}
		}
		if (left->map != NULL) {
			left->map->release();
		}
		if (left->memory != NULL) {
			left->memory->release();
		}
		if (left->surface != NULL) {
			MiniIOSurfaceDrop(left->surface);
		}
		*left = fLeft[--fLeftCount];
	}
}

/*
 * Everything of the client's given back, with the lock held (which freeBuffer() may let go of for a while): its buffers,
 * those given back early that the GPU is done with now, and those kept for it.
 */
void
HakiosGPUUserClient::giveBack(void)
{
	for (uint32_t i = 0; i < GPU_BUFFERS; i++) {
		if (fBuffers[i].memory != NULL) {
			freeBuffer(&fBuffers[i]);
		}
	}
	reap();
	for (uint32_t i = 0; i < GPU_KEPT; i++) {
		dropKept(&fKept[i]);
	}
}

IOReturn
HakiosGPUUserClient::clientClose(void)
{
	if (fBuffers != NULL) {
		IOLockLock(gGPULock);
		for (unsigned i = 0; i < GPU_CLIENTS; i++) {
			if (gGPUClients[i] == this) {
				gGPUClients[i] = NULL;
			}
		}
		/*
		 * Closed before anything is given back, not after: the waits here and in freeBuffer() let go of the lock, and a call
		 * on its way that took it then put its buffer into a place already passed, which nobody gave back -- wired pages,
		 * GPU addresses and a surface held for good. Now nothing is put into the table once this is set (newBuffer,
		 * gemNew) and nothing more is kept (keep).
		 */
		fClosed = true;
		/*
		 * what the client had the GPU do last may still be going on, in these buffers (its own last submission: every fence
		 * of its buffers is one of its own. Not all the GPU had been given -- another program's second of work queued behind
		 * it was waited for here, and then said to be a GPU that had stopped answering, reset or given up for the run)
		 */
		if (hakios_gpu_ready() && fLastFence != 0) {
			gpuWait(fLastFence, gpuEndMs());
		}
		giveBack();
		if (fLeftCount != 0) {
			IOLog("HakiosGPU: the GPU is not done with %u buffers of a program that is gone: they stay its own\n", fLeftCount);
		}
		IOLockUnlock(gGPULock);
	}
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

void
HakiosGPUUserClient::free(void)
{
	if (fBuffers != NULL) {
		/*
		 * (what is still here: a buffer given back by a call that was waiting for the GPU while the client closed -- early,
		 * to be freed once the GPU is done -- or everything, for a client that never was closed. Given back as at close;
		 * the table is empty after clientClose() otherwise, as nothing is put into it once it has closed.)
		 */
		if (gGPULock != NULL) {
			IOLockLock(gGPULock);
			fClosed = true;
			giveBack();
			IOLockUnlock(gGPULock);
		}
		IODelete(fBuffers, struct gpu_buffer, GPU_BUFFERS);
		fBuffers = NULL;
	}
	if (fTask != NULL) {
		task_deallocate(fTask);
		fTask = NULL;
	}
	if (fLeft != NULL) {
		IODelete(fLeft, struct gpu_left, fLeftRoom);
		fLeft = NULL;
		fLeftRoom = 0;
	}
	IOUserClient::free();
}

struct gpu_buffer *
HakiosGPUUserClient::buffer(uint32_t handle)
{
	if (handle == 0 || handle > GPU_BUFFERS || fBuffers[handle - 1].memory == NULL) {
		/* (a program that names a buffer it has given back draws into somebody else's next: worth knowing) */
		if (handle != 0 && fStrangers++ < 16) {
			IOLog("HakiosGPU: buffer %u is asked for and is not there\n", handle);
		}
		return NULL;
	}
	return &fBuffers[handle - 1];
}

/*
 * A handle and addresses of the GPU's for `size` bytes of a memory descriptor, from byte `from`
 * of it on (wired memory; both in whole pages). With the lock held; NULL: there is no room.
 */
struct gpu_buffer *
HakiosGPUUserClient::newBuffer(IOMemoryDescriptor * memory, uint64_t from, uint64_t size, uint32_t flags, uint32_t * handle,
    uint64_t shift, uint64_t length, bool coherent)
{
	struct gpu_buffer * b = NULL;
	bool mapped = true;

	/*
	 * (the client has closed: clientClose() is giving its buffers back, or has, and one put in now -- the memory of a call
	 * that was on its way, prepared before the lock was taken -- would be nobody's to give back: wired pages, GPU addresses
	 * and a surface held for good. The caller undoes what it made, as for no room.)
	 */
	if (fClosed) {
		return NULL;
	}
	for (uint32_t n = 0; n < GPU_BUFFERS; n++) {
		uint32_t i = (fNextBuffer + n) % GPU_BUFFERS;

		if (fBuffers[i].memory == NULL) {
			b = &fBuffers[i];
			*handle = i + 1;
			fNextBuffer = i + 1;
			break;
		}
	}
	/* (where the memory begins, and how much of it is in one piece: `shift`'s first page starts that much before it) */
	IOByteCount piece = 0;
	const uint64_t first = memory->getPhysicalSegment(from, &piece, kIOMemoryMapperNone) - shift;

	if (b == NULL || (b->address = hakios_gpu_address(size, first, piece)) == 0) {
		if (gpuRefusalSaid()) {
			IOLog("HakiosGPU: no %s left for a buffer of %llu bytes\n", b ? "addresses" : "handles", size);
		}
		return NULL;
	}
	for (uint64_t offset = 0; offset < size && mapped; offset += 4096) {
		IOByteCount got = 0;
		addr64_t phys;

		/*
		 * `shift`: memory that does not start on a page of the GPU's (a program's own, which a
		 * surface was made around): GPU page n holds the physical page that byte n * 4096 - shift
		 * of the memory is in, so the memory's first byte is at the buffer's `shift`. No byte past
		 * `length` is asked for: the last page is the one the last byte is in.
		 */
		if (shift != 0 || length != 0) {
			uint64_t at = offset > shift ? offset - shift : 0;

			if (length != 0 && at >= length) {
				at = length - 1;
			}
			phys = memory->getPhysicalSegment(from + at, &got, kIOMemoryMapperNone) & ~(addr64_t) 4095;
		} else {
			phys = memory->getPhysicalSegment(from + offset, &got, kIOMemoryMapperNone);
		}

		mapped = phys != 0 && hakios_gpu_map(b->address + offset, phys, flags & MSM_BO_GPU_READONLY, coherent);
	}
	hakios_gpu_mapped(b->address, size);
	if (!mapped) {
		(void)hakios_gpu_unmap(b->address, size);
		hakios_gpu_address_free(b->address, size);
		IOLog("HakiosGPU: a buffer of %llu bytes cannot be entered into the GPU's address space\n", size);
		return NULL;
	}
	b->size = size;
	b->flags = flags;
	b->seed = 0;
	b->pushed = 0;
	b->seen = false;
	b->fence = 0;
	b->flushSize = 0;
	b->flushed = 0;
	b->surface = NULL;
	b->map = NULL;
	b->client = false;
	b->coherent = coherent;
	b->pages = NULL;
	b->pageCount = 0;
	fBufferCount++;
	fBufferBytes += size;
	return b;
}

/* With the lock held. */
void
HakiosGPUUserClient::dropKept(struct gpu_kept * k)
{
	if (k->memory == NULL) {
		return;
	}
	if (hakios_gpu_ready()) {
		if (hakios_gpu_unmap(k->address, k->size)) {
			hakios_gpu_address_free(k->address, k->size);
		} else {
			k->memory->retain();    /* (the 3D core may still reach them: the pages, and the addresses, stay its own) */
		}
	}
	k->memory->release();
	k->memory = NULL;
	fKeptBytes -= k->size;
}

/* With the lock held, the GPU done with the buffer: kept if it is worth it (those kept longest make way). */
bool
HakiosGPUUserClient::keep(IOMemoryDescriptor * memory, uint8_t * kernel, uint64_t address, uint64_t size, uint32_t flags)
{
	if (flags & GPU_BUFFER_HOST) {
		return false;                   /* the program's own pages: never another's */
	}
	if (fClosed) {
		return false;                   /* (the kept ones were given back as the client closed: none is kept after) */
	}
	struct gpu_kept * place = NULL;

	if (gGPUKeep == 0 || size < GPU_KEEP_FROM || size > GPU_KEPT_BYTES / 4 || memory == NULL ||
	    (kernel == NULL && OSDynamicCast(IOBufferMemoryDescriptor, memory) == NULL)) {
		return false;
	}
	for (;;) {
		struct gpu_kept * oldest = NULL;

		place = NULL;
		for (uint32_t i = 0; i < GPU_KEPT; i++) {
			if (fKept[i].memory == NULL) {
				place = place != NULL ? place : &fKept[i];
			} else if (oldest == NULL || fKept[i].since < oldest->since) {
				oldest = &fKept[i];
			}
		}
		if (place != NULL && fKeptBytes + size <= GPU_KEPT_BYTES) {
			break;
		}
		dropKept(oldest);
	}
	place->memory = memory;
	place->kernel = kernel != NULL ? kernel : (uint8_t *) OSDynamicCast(IOBufferMemoryDescriptor, memory)->getBytesNoCopy();
	place->address = address;
	place->size = size;
	place->flags = flags;
	place->since = mach_absolute_time();
	fKeptBytes += size;
	return true;
}

IOReturn
HakiosGPUUserClient::gemNew(struct msm_gem_new * request)
{
	uint64_t size = round_page_64(request->size), began = mach_absolute_time();
	struct gpu_buffer * b;
	IOBufferMemoryDescriptor * memory;

	if (size == 0 || size > GPU_BUFFER_MAX) {
		return kIOReturnBadArgument;
	}
	/* one kept of this size and kind, if there is one (the one kept last: likeliest still in the caches' way) */
	IOLockLock(gGPULock);
	if (fClosed) {
		IOLockUnlock(gGPULock);
		return kIOReturnNotOpen;                /* (nothing is put in the table once the client has closed: newBuffer) */
	}
	struct gpu_kept * found = NULL;
	uint64_t old;

	nanoseconds_to_absolutetime(GPU_KEPT_SECONDS * NSEC_PER_SEC, &old);
	for (uint32_t i = 0; i < GPU_KEPT; i++) {
		struct gpu_kept * k = &fKept[i];

		if (k->memory != NULL && began - k->since > old) {
			dropKept(k);
		}

		if (k->memory != NULL && k->size == size && k->flags == request->flags && (found == NULL || k->since > found->since)) {
			found = k;
		}
	}
	for (uint32_t n = 0; found != NULL && n < GPU_BUFFERS; n++) {
		uint32_t h = (fNextBuffer + n) % GPU_BUFFERS;

		if (fBuffers[h].memory == NULL) {
			b = &fBuffers[h];
			bzero(b, sizeof(*b));
			b->memory = found->memory;
			b->kernel = found->kernel;
			b->address = found->address;
			b->size = found->size;
			b->flags = found->flags;
			fNextBuffer = h + 1;
			fBufferCount++;
			fBufferBytes += size;
			request->handle = h + 1;
			found->memory = NULL;
			fKeptBytes -= size;
			gGPUStat.given_again++;
			IOLockUnlock(gGPULock);
			if (gGPUKeep == 2 && b->kernel != NULL) {
				bzero(b->kernel, (size_t) b->size);
			}
			return kIOReturnSuccess;
		}
	}
	IOLockUnlock(gGPULock);
	/*
	 * The memory is no task's (pageable, wired here by prepare(), mapped only into the client that asks for it), not
	 * the kernel's: kernel buffers come from the kernel's shared data range, which the Metal clients' buffers filled until
	 * every allocation of the system's, IOSurfaces' too, failed with KERN_NO_SPACE. The zeroes are pushed out of the cache
	 * through a passing kernel mapping.
	 */
	for (int attempt = 0; attempt < 2; attempt++) {
		/* (its pages, which prepare() takes one after another, in pieces that the SMMU can hold in one entry each) */
		const bool pieces = hakios_pieces_begin((vm_size_t) size, hakios_gpu_piece_largest(), false);

		memory = IOBufferMemoryDescriptor::inTaskWithOptions(NULL, kIODirectionInOut | kIOMemoryPageable |
		    (gGPUCached ? 0 : kIOMapWriteCombineCache), (vm_size_t) size, PAGE_SIZE);
		if (memory != NULL && memory->prepare() != kIOReturnSuccess) {
			memory->release();
			memory = NULL;
		}
		if (pieces) {
			hakios_pieces_end();
		}
		/* (none: every program's kept buffers let go, and once more) */
		if (memory != NULL || attempt != 0 || hakios_gpu_trim_all() == 0) {
			break;
		}
	}
	if (memory != NULL && gGPUNewBzero == 0) {
		/*
		 * The pages are new to the VM object and came zeroed when prepare() wired them (vm_page_zero_fill), through
		 * the cached physical map: only those lines are pushed out, page run by page run, there. No second zeroing and
		 * no passing kernel mapping (2.5% of the render thread's kernel time was this bzero; DRAW-STATE-PLAN.md 12.2).
		 */
		for (uint64_t offset = 0; offset < size;) {
			IOByteCount got = 0;
			addr64_t phys = memory->getPhysicalSegment(offset, &got, kIOMemoryMapperNone);

			if (phys == 0 || got == 0) {
				break;
			}
			got = MIN(got, size - offset);
			flush_dcache64(phys, (unsigned) got, TRUE);
			offset += got;
		}
		hakios_gpu_to_memory(NULL, 0);          /* (a barrier) */
	} else if (memory != NULL) {
		IOMemoryMap * passing = memory->map(kIOMapAnywhere | kIOMapDefaultCache);
		if (passing != NULL) {
			bzero((void *) passing->getVirtualAddress(), (size_t) size);
			hakios_gpu_to_memory((void *) passing->getVirtualAddress(), size);
			passing->release();
		}
	}
	if (memory == NULL) {
		/* Why: the same size from the kernel's shared data range directly, for its error */
		static uint32_t asked;
		if (asked++ < 6) {
			vm_offset_t probe = 0;
			kern_return_t kr = kmem_alloc(kernel_map, &probe, (vm_size_t) size, (kma_flags_t)(KMA_DATA_SHARED | KMA_ZERO), VM_KERN_MEMORY_IOKIT);
			IOLog("HakiosGPU: kmem_alloc of the same %llu bytes: %d; free pages %u, wired %u\n", size, kr, vm_page_free_count,
			    vm_page_wire_count);
			if (kr == KERN_SUCCESS) {
				kmem_free(kernel_map, probe, (vm_size_t) size);
			}
		}
		IOLog("HakiosGPU: no memory for a buffer of %llu bytes (%u buffers, %llu MB with this client)\n", size, fBufferCount,
		    fBufferBytes >> 20);
		return kIOReturnNoMemory;
	}
	IOLockLock(gGPULock);
	b = newBuffer(memory, 0, size, request->flags, &request->handle);
	if (b != NULL) {
		b->memory = memory;
		b->kernel = NULL;               /* (no kernel mapping is kept: gpu_cached=1 and gpu_keep=2 have nothing to clear) */
		gGPUStat.made++;
		gGPUStat.making += mach_absolute_time() - began;
	}
	IOLockUnlock(gGPULock);
	if (b == NULL) {
		memory->release();
		return kIOReturnNoMemory;
	}
	return kIOReturnSuccess;
}

IOReturn
HakiosGPUUserClient::hostBuffer(struct hakios_host * request)
{
	const uint64_t start = trunc_page_64(request->address), end = round_page_64(request->address + request->bytes);
	const uint64_t from = request->address - start, size = (request->bytes + 4095) & ~4095ull;
	struct gpu_buffer * b;
	IOMemoryDescriptor * memory;
	IOReturn ret;

	/*
	 * (the size before it is rounded: bytes within 4095 of 2^64 round to a size of 0, which passed, and the GPU address
	 * given for it was given again to the next buffer)
	 */
	if (request->bytes == 0 || request->bytes > GPU_BUFFER_MAX || (request->address & 4095) != 0 || size == 0 ||
	    size > GPU_BUFFER_MAX || end <= start) {
		return kIOReturnBadArgument;
	}
	memory = IOMemoryDescriptor::withAddressRange(start, end - start, kIODirectionInOut, fTask);
	if (memory == NULL) {
		return kIOReturnNoMemory;
	}
	if ((ret = memory->prepare()) != kIOReturnSuccess) {
		memory->release();
		return ret;
	}
	IOMemoryMap * map = memory->map(kIOMapAnywhere);       /* the kernel's view, to push the program's writes out of the cache */
	if (map == NULL) {
		memory->complete();
		memory->release();
		return kIOReturnVMError;
	}
	IOLockLock(gGPULock);
	b = newBuffer(memory, from, size, GPU_BUFFER_HOST | (request->flags & MSM_BO_GPU_READONLY), &request->handle);
	if (b != NULL) {
		b->memory = memory;
		b->map = map;
		b->kernel = (uint8_t *) map->getVirtualAddress() + from;
		b->flushSize = request->bytes;
		b->seen = true;                 /* the program writes it whenever it likes: pushed out for every submission */
	}
	IOLockUnlock(gGPULock);
	if (b == NULL) {
		map->release();
		memory->complete();
		memory->release();
		return kIOReturnNoMemory;
	}
	return kIOReturnSuccess;
}

/*
 * The memory of an IOSurface as a buffer: its pixels, from the page after the surface's shared
 * state on (MiniIOSurface.h). The surface is held for as long as the buffer is there. A surface
 * that is a buffer of this client's already is that buffer again, as with Linux's handles: so
 * the client must not be giving that buffer back at the same moment (freedreno asks under the
 * lock it gives buffers back under). Asked only to describe (kHakiosDescribe), no buffer is made.
 */
IOReturn
HakiosGPUUserClient::surfaceBuffer(struct hakios_surface * request)
{
	MiniIOSurface * s = MiniIOSurfaceCopy(request->surface);
	struct gpu_buffer * b = NULL;
	IOMemoryDescriptor * memory;
	uint64_t size, began = mach_absolute_time();

	if (s == NULL) {
		return kIOReturnNotFound;
	}
	if (s->client != NULL) {
		return clientSurfaceBuffer(s, request, began);
	}
	/* (the pixels: after the page of shared state; a child's are its parent's, from the page on that they begin in) */
	IOMemoryDescriptor * const of = s->parent != NULL ? s->parent->memory : s->memory;
	const uint64_t from = trunc_page_64(PAGE_SIZE + (uint64_t) s->within), inside = PAGE_SIZE + (uint64_t) s->within - from;

	size = round_page_64(inside + s->info.allocSize);
	memory = IOSubMemoryDescriptor::withSubRange(of, from, size, kIODirectionInOut);
	if (memory == NULL || size == 0 || size > GPU_BUFFER_MAX) {
		OSSafeReleaseNULL(memory);
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	/*
	 * (the GPU's buffer runs past the surface: freedreno lays an image out with its height aligned to four
	 * rows, and SpringBoard's 2622x1206 surfaces -- 1208 rows of 10496 bytes -- were refused for wanting
	 * 14 KB more than they have; the pages past the end repeat the last one, as for a program's memory. A row wider than
	 * any picture is memory, MiniIOSurface.cpp's memoryRow: no image is laid out in it, and four more of it are not mapped)
	 */
	uint64_t mapped = round_page_64(size + (s->info.width > 16384 ? 0 : 4 * (uint64_t)s->info.bytesPerRow)) + PAGE_SIZE;

	request->size = mapped;
	/*
	 * Multi-plane surfaces (CoreVideo '420f'/'420v') carry a synthetic top-level IOSurfaceBytesPerRow
	 * (~allocSize / height, e.g. 2516 for 1654x1240 or 2884 for 1920x1080) while plane 0 holds the actual
	 * luma stride (1664, 1920). ArcturusEngine's two-plane NV12 path (Texture::wrapTwoPlanes) uses
	 * SurfaceInfo::rowBytes and offset as plane 0's pitch and start, so report plane 0's geometry here.
	 */
	request->offset = (uint32_t) (inside + (s->info.planeCount >= 2 ? s->planes[0].offset : s->info.offset));
	request->rowBytes = s->info.planeCount >= 2 ? s->planes[0].bytesPerRow : s->info.bytesPerRow;
	request->width = s->info.width;
	request->height = s->info.height;
	request->pixelFormat = s->info.pixelFormat;
	request->planes = s->info.planeCount;
	if (s->ubwcPitch != 0) {
		request->rowBytes = s->ubwcPitch;
		request->planes |= kHakiosSurfaceCompressed;
	}
	if (request->handle == kHakiosDescribe) {
		request->handle = 0;
		memory->release();
		MiniIOSurfaceDrop(s);
		return kIOReturnSuccess;
	}

	/* gpu_push_track: the pixels' physical pages, for the pmap's word on who has touched them (the memory is wired) */
	uint32_t pageCount = (uint32_t) (size / PAGE_SIZE);
	/* The board's reserved scanout pixels are Normal non-cacheable in every CPU mapping
	 * (wimg_to_pte). The barrier at the end of submit's push loop suffices. Contiguous
	 * IOBuffer allocations from ordinary RAM still need the pmap watch. */
	bool uncached = s->scanoutPhys != 0 && OSDynamicCast(IOBufferMemoryDescriptor, s->memory) == NULL;
	ppnum_t * pages = gGPUPushTrack && !uncached ? IONew(ppnum_t, pageCount) : NULL;

	for (uint32_t i = 0; pages != NULL && i < pageCount; i++) {
		IOByteCount got = 0;
		addr64_t phys = of->getPhysicalSegment(from + (uint64_t) i * PAGE_SIZE, &got, kIOMemoryMapperNone);

		if (phys == 0 || (phys & PAGE_MASK) != 0) {
			IODelete(pages, ppnum_t, pageCount);
			pages = NULL;
			break;
		}
		pages[i] = (ppnum_t) (phys >> PAGE_SHIFT);
	}
	IOLockLock(gGPULock);
	for (uint32_t i = 0; i < GPU_BUFFERS; i++) {
		if (fBuffers[i].memory != NULL && fBuffers[i].surface == s) {
			b = &fBuffers[i];
			request->handle = i + 1;
			break;
		}
	}
	if (b != NULL) {
		memory->release();
		MiniIOSurfaceDrop(s);
	} else if ((b = newBuffer(of, from, mapped, 0, &request->handle, 0, size)) != NULL) {
		b->memory = memory;
		b->kernel = uncached ? NULL : s->kpixels - inside;
		b->flushSize = size;
		b->surface = s;
		b->pages = pages;
		b->pageCount = pageCount;
		pages = NULL;
		gGPUStat.surfaces++;
	}
	if (pages != NULL) {
		IODelete(pages, ppnum_t, pageCount);
	}
	gGPUStat.taking += mach_absolute_time() - began;
	IOLockUnlock(gGPULock);
	if (b == NULL) {
		memory->release();
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	return kIOReturnSuccess;
}

/*
 * A surface made around memory of a program's own (IOSurfaceAddress): its pages are held in place
 * already (MiniIOSurface's prepare()), so they are entered into the GPU's address space as they
 * are. The memory need not start on a page of the GPU's: the buffer starts on the page its first
 * byte is in, and the pixels at that byte's place in it, which goes back to the program as more of
 * the offset. The rows are the program's and the GPU may not take them; that is for the program's
 * side to see in the description (rowBytes). iconservicesagent and SpringBoard hand the window
 * server every icon this way; refused, the home screen's draws had no textures and it stayed black.
 */
IOReturn
HakiosGPUUserClient::clientSurfaceBuffer(MiniIOSurface * s, struct hakios_surface * request, uint64_t began)
{
	struct gpu_buffer * b = NULL;
	uint64_t length = s->info.allocSize, shift = s->clientAddress & 4095, size;

	/* (a page more than the memory: freedreno lays an image out with its height aligned to four
	 * rows, and a 41-row icon was refused for wanting 44; the page past the end repeats the last
	 * one of the memory, so whatever reads there reads the program's own bytes) */
	size = round_page_64(shift + length) + PAGE_SIZE;
	if (length == 0 || size > GPU_BUFFER_MAX) {
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	request->size = size;
	request->offset = (uint32_t) ((s->info.planeCount >= 2 ? s->planes[0].offset : s->info.offset) + shift);
	if (gGPUClientSnapshot && s->kpixels != NULL) {          /* (as the copy below will be) */
		request->size = round_page_64(length + 4 * (uint64_t) s->info.bytesPerRow) + PAGE_SIZE;
		request->offset = (uint32_t) (s->info.planeCount >= 2 ? s->planes[0].offset : s->info.offset);
	}
	request->rowBytes = s->info.planeCount >= 2 ? s->planes[0].bytesPerRow : s->info.bytesPerRow;
	request->width = s->info.width;
	request->height = s->info.height;
	request->pixelFormat = s->info.pixelFormat;
	request->planes = s->info.planeCount;
	if (request->handle == kHakiosDescribe) {
		request->handle = 0;
		MiniIOSurfaceDrop(s);
		return kIOReturnSuccess;
	}

	IOLockLock(gGPULock);
	for (uint32_t i = 0; i < GPU_BUFFERS; i++) {
		if (fBuffers[i].memory != NULL && fBuffers[i].surface == s) {
			b = &fBuffers[i];
			request->handle = i + 1;
			break;
		}
	}
	if (b != NULL) {
		MiniIOSurfaceDrop(s);
	} else if (gGPUClientSnapshot && s->snapshot != NULL) {
		/* the copy made with the surface (MiniIOSurface.h `snapshot`), again if its maker has written it since */
		IOBufferMemoryDescriptor * copy = s->snapshot;

		s->refreshSnapshot();
		uint64_t mapped = copy->getLength();

		request->size = mapped;
		request->offset = (uint32_t) s->info.offset;
		if ((b = newBuffer(copy, 0, mapped, 0, &request->handle)) != NULL) {
			copy->retain();
			b->memory = copy;
			b->kernel = (uint8_t *) copy->getBytesNoCopy();
			b->surface = s;
			b->seed = s->snapshotSeed;
			gGPUStat.surfaces++;
		}
	} else if (gGPUClientSnapshot && s->kpixels != NULL) {
		/*
		 * (boot-arg gpu_client_snapshot, default 1) The pixels as they are now, copied into memory of the GPU's
		 * own, rather than the program's pages themselves: iconservicesagent hands the window server an icon
		 * made around its own memory and then draws the next picture -- a label -- into that same memory, and the
		 * icons on the home screen had the labels of other icons in their lower part. The
		 * window server takes such a surface when it has been drawn; what it is to show is what was there then.
		 */
		IOBufferMemoryDescriptor * copy = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
		    kIODirectionInOut | kIOMemoryKernelUserShared | (gGPUCached ? 0 : kIOMapWriteCombineCache),
		    (vm_size_t) round_page_64(length + 4 * (uint64_t) s->info.bytesPerRow) + PAGE_SIZE, PAGE_SIZE);

		if (copy != NULL) {
			uint64_t mapped = copy->getLength();

			memcpy(copy->getBytesNoCopy(), s->kpixels, (size_t) length);
			request->size = mapped;
			request->offset = (uint32_t) s->info.offset;
			if ((b = newBuffer(copy, 0, mapped, 0, &request->handle)) != NULL) {
				b->memory = copy;
				b->kernel = (uint8_t *) copy->getBytesNoCopy();
				b->surface = s;
				gGPUStat.surfaces++;
			} else {
				copy->release();
			}
		}
	} else if ((b = newBuffer(s->client, 0, size, s->clientReadOnly ? MSM_BO_GPU_READONLY : 0, &request->handle, shift,
	    length)) != NULL) {
		/* (pages its maker may only read are the GPU's to read only: it reaches them past the maker's mapping, and they
		 * may be a file's, shared with every other program that maps it) */
		s->client->retain();
		b->memory = s->client;
		b->kernel = s->kpixels;
		b->flushSize = length;
		b->surface = s;
		gGPUStat.surfaces++;
	}
	gGPUStat.taking += mach_absolute_time() - began;
	IOLockUnlock(gGPULock);
	if (b == NULL) {
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	return kIOReturnSuccess;
}

/*
 * Pages of the client's own as a buffer, as Linux's userptr: wired for as long as the buffer is there,
 * entered into the GPU's address space so that it goes by the processors' caches (hakios_gpu_coherent(); the caller is
 * told by MSM_BO_CACHED_COHERENT). A GPU that cannot has them pushed out of the cache at every submission that names
 * them, and the caller drops its lines of what the GPU wrote: Geekbench lends some hundreds of MB, which took longer
 * than the GPU's work, with the lock every program's work waits for held. Vulkan's VK_EXT_external_memory_host over it (Turnip, components/metal/tools/mesa/darwin-drm): Metal's
 * no-copy buffers, CoreAnimation's backing stores.
 */
IOReturn
HakiosGPUUserClient::userBuffer(struct hakios_user_memory * request)
{
	IOMemoryDescriptor * memory = NULL;
	struct gpu_buffer * b;
	uint64_t began = mach_absolute_time();

	if ((request->address & PAGE_MASK) || (request->size & PAGE_MASK) || request->size == 0 ||
	    request->size > GPU_BUFFER_MAX) {
		static uint32_t said;

		if (said++ < 8) {
			IOLog("HakiosGPU: pages at %#llx (%llu bytes) of the client's: not whole pages of %u bytes\n",
			    request->address, request->size, (unsigned) PAGE_SIZE);
		}
		return kIOReturnBadArgument;
	}
	/* pages the client may only read (a window server's view of another program's backing store): the GPU reads them only */
	const bool coherent = hakios_gpu_coherent();
	IOReturn prepared = kIOReturnNoMemory;

	request->flags = coherent ? MSM_BO_CACHED_COHERENT : 0;
	for (int pass = 0; pass < 2 && prepared != kIOReturnSuccess; pass++) {
		memory = IOMemoryDescriptor::withAddressRange(request->address, request->size,
		    pass == 0 ? kIODirectionInOut : kIODirectionOut, fTask);
		if (memory == NULL) {
			IOLog("HakiosGPU: pages at %#llx (%llu bytes) of the client's: no descriptor\n", request->address, request->size);
			return kIOReturnNoMemory;
		}
		prepared = memory->prepare();
		if (prepared != kIOReturnSuccess) {
			memory->release();
			memory = NULL;
		} else if (pass == 1) {
			request->flags |= MSM_BO_GPU_READONLY;
		}
	}
	if (memory == NULL) {
		static uint32_t said;

		if (said++ < 8) {
			IOLog("HakiosGPU: pages at %#llx (%llu bytes) of the client's cannot be wired: %#x\n",
			    request->address, request->size, prepared);
		}
		return kIOReturnVMError;
	}
	IOLockLock(gGPULock);
	b = newBuffer(memory, 0, request->size, request->flags, &request->handle, 0, 0, coherent);
	if (b != NULL) {
		b->memory = memory;             /* (its pages unwired as it goes: IOGeneralMemoryDescriptor::free) */
		b->kernel = NULL;
		b->client = true;
		b->seen = true;
		gGPUStat.surfaces++;
	}
	gGPUStat.taking += mach_absolute_time() - began;
	IOLockUnlock(gGPULock);
	if (b == NULL) {
		static uint32_t said;

		if (said++ < 8) {
			IOLog("HakiosGPU: pages at %#llx (%llu bytes) of the client's: no room for them in the GPU\n",
			    request->address, request->size);
		}
		memory->complete();
		memory->release();
		return kIOReturnNoMemory;
	}
	return kIOReturnSuccess;
}

IOReturn
HakiosGPUUserClient::gemInfo(struct msm_gem_info * request)
{
	struct gpu_buffer * b;
	IOReturn ret = kIOReturnSuccess;

	IOLockLock(gGPULock);
	b = buffer(request->handle);
	if (b == NULL) {
		ret = kIOReturnBadArgument;
	} else if (request->info == MSM_INFO_GET_OFFSET) {
		request->value = (uint64_t) request->handle << 32;      /* nobody maps by it here */
	} else if (request->info == MSM_INFO_GET_IOVA) {
		/*
		 * The address the buffer was given when it was made, and the buffer's until it is
		 * given back. Nothing here ever moves a live buffer, so a caller may ask once and
		 * keep the answer -- which is what freedreno does (fd_bo_init_common).
		 */
		request->value = b->address;
	} else if (request->info == MSM_INFO_SET_IOVA) {
		/*
		 * Where a buffer goes is not the program's to choose here: every client is in the
		 * one SMMU context 0, so an address one program picked would be a place in every
		 * other program's space as well. Linux draws the line in the same place for the
		 * two parameters that describe a space -- VA_START and VA_SIZE are refused unless
		 * the client has page tables of its own (adreno_gpu.c, adreno_get_param) -- and
		 * placing a buffer is the stronger request of the two. Said once, by name, rather
		 * than returned as a bare code nobody can look up.
		 */
		if (!gGPUSaidSetIova) {
			gGPUSaidSetIova = true;
			IOLog("HakiosGPU: a program asked to place buffer %u at %#llx itself: refused. There is one "
			    "page table here for every client, so addresses are the kernel's to give and "
			    "MSM_INFO_GET_IOVA is how to learn them\n", request->handle, request->value);
		}
		ret = kIOReturnUnsupported;
	} else if (request->info == MSM_INFO_GET_FLAGS) {
		request->value = b->flags;
	} else if (request->info != MSM_INFO_SET_NAME) {            /* a name for somebody's debugger: not kept */
		ret = kIOReturnUnsupported;
	}
	IOLockUnlock(gGPULock);
	return ret;
}

/*
 * gpu_push_track, with the lock held: the pages of surface buffer B that programs have read or written since its last
 * push, out of the cache now (all of them the first time: the kernel cleared the memory through its own mapping, which
 * the pmap does not watch). Each is given back to the pmap's watch before it is pushed, so that a touch from then on
 * marks it again. A page the pmap will not watch (a program has its mapping wired) ends the watch of B: all of B is
 * pushed out, and from then on by the rule before. True: B has been dealt with.
 */
bool
HakiosGPUUserClient::pushTouched(struct gpu_buffer * b, uint64_t began)
{
	MiniIOSurface * s = b->surface;
	uint64_t pushed = 0, start = mach_absolute_time();
	bool all = b->pushed == 0;
	uint32_t rearmed = 0;

	for (uint32_t p = 0; p < b->pageCount;) {
		uint32_t q = p;

		while (q < b->pageCount && (all || (pmap_get_refmod(b->pages[q]) & GPU_PAGE_TOUCHED) != 0)) {
			if (!pmap_clear_refmod_unwired(b->pages[q])) {
				static uint32_t said;

				if (said++ < 4) {
					IOLog("HakiosGPU: surface %u (%s's, %ux%u): page %u of %u is not the pmap's to watch (wired in a "
					    "program): pushed out of the cache by seed, mapping and age from now on\n", s->sid, s->maker,
					    s->info.width, s->info.height, q, b->pageCount);
				}
				IODelete(b->pages, ppnum_t, b->pageCount);
				b->pages = NULL;
				b->pageCount = 0;
				gGPUStat.refused++;
				hakios_gpu_to_memory(b->kernel, b->flushSize ? b->flushSize : b->size);
				gGPUStat.flushed += b->flushSize ? b->flushSize : b->size;
				gpuPushCounted(s->maker, GPU_PUSH_FIRST, b->flushSize ? b->flushSize : b->size);
				b->seed = s->shared()->seed;
				b->pushed = began;
				return true;
			}
			q++;
		}
		if (q == p) {
			p++;
			continue;
		}
		hakios_gpu_to_memory(b->kernel + (uint64_t) p * PAGE_SIZE, (uint64_t) (q - p) * PAGE_SIZE);
		pushed += (uint64_t) (q - p) * PAGE_SIZE;
		rearmed += q - p;
		p = q;
	}
	gGPUStat.flushed += pushed;
	gGPUStat.untouched += (uint64_t) b->pageCount * PAGE_SIZE - pushed;
	gGPUStat.rearmed += rearmed;
	gGPUStat.rearming += mach_absolute_time() - start;
	if (pushed != 0) {
		gpuPushCounted(s->maker, all ? GPU_PUSH_FIRST : GPU_PUSH_TOUCHED, pushed);
	}
	b->seed = s->shared()->seed;
	b->pushed = began;
	return true;
}

/*
 * A program's submission just before the window server's next frame, that would still be worked on when it comes: given
 * after it (gpu_turn_us). With the lock held, which is let go of while waiting.
 */
void
HakiosGPUUserClient::turnWait(const struct msm_gem_submit * request, const struct msm_gem_submit_bo * bos)
{
	const uint32_t took = hakios_gpu_took(fLastFence);
	uint64_t began = mach_absolute_time(), takes, late, until;
	const uint64_t frame = gGPUTurn.last;

	/* (what its work takes: the longest of late, forgotten a quarter at a time) */
	fTakes = took > fTakes - fTakes / 4 ? took : fTakes - fTakes / 4;
	if (hakios_gpu_turn_us == 0 || fTakes < GPU_TURN_LEAST_US) {
		return;
	}
	nanoseconds_to_absolutetime((uint64_t) MIN(fTakes, GPU_TURN_MOST_US) * NSEC_PER_USEC, &takes);
	nanoseconds_to_absolutetime((uint64_t) MIN(hakios_gpu_turn_us, 4000u) * NSEC_PER_USEC, &late);
	until = adreno_turn_wait(&gGPUTurn, began, takes, late);
	if (until == 0) {
		return;
	}
	for (uint32_t i = 0; i < request->nr_bos; i++) {
		const uint32_t flags = bos[i].flags;
		struct gpu_buffer * b = (flags & (MSM_SUBMIT_BO_READ | MSM_SUBMIT_BO_WRITE)) == MSM_SUBMIT_BO_READ ? NULL :
		    buffer(bos[i].handle);

		if (b != NULL && b->surface != NULL && gpuAppSized(b->surface)) {
			return;
		}
	}
	while (gGPUTurn.last == frame && mach_absolute_time() < until) {
		AbsoluteTime deadline = until;

		if (IOLockSleepDeadline(gGPULock, &gGPUTurn, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
			break;
		}
	}
	gGPUTurnWaits++;
	gGPUTurnMissed += gGPUTurn.last == frame;
	gGPUTurnWaited += mach_absolute_time() - began;
}

IOReturn
HakiosGPUUserClient::submit(struct msm_gem_submit * request)
{
	struct msm_gem_submit_bo * bos = NULL;
	struct msm_gem_submit_cmd * cmds = NULL;
	uint64_t addresses[GPU_SUBMIT_CMDS];
	uint32_t words[GPU_SUBMIT_CMDS], count = 0;
	uint64_t began, nanos, again;
	const uint64_t entered = mach_absolute_time();
	IOReturn ret = kIOReturnBadArgument;

	if (request->nr_cmds == 0 || request->nr_cmds > GPU_SUBMIT_CMDS || request->nr_bos == 0 || request->nr_bos > GPU_SUBMIT_BOS) {
		if (gpuRefusalSaid()) {
			IOLog("HakiosGPU: a submission of %u command buffers in %u buffers: not taken\n", request->nr_cmds, request->nr_bos);
		}
		return kIOReturnBadArgument;
	}
	bos = IONew(struct msm_gem_submit_bo, request->nr_bos);
	cmds = IONew(struct msm_gem_submit_cmd, request->nr_cmds);
	if (bos == NULL || cmds == NULL) {
		ret = kIOReturnNoMemory;
		goto out;
	}
	if (copyin((user_addr_t) request->bos, bos, request->nr_bos * sizeof(*bos)) != 0 ||
	    copyin((user_addr_t) request->cmds, cmds, request->nr_cmds * sizeof(*cmds)) != 0) {
		ret = kIOReturnVMError;
		goto out;
	}
	IOLockLock(gGPULock);
	/*
	 * A surface this submission draws into that the display's driver is copying to the panel right now: waited for, the
	 * lock let go meanwhile (MiniIOSurface shownReading). A copy takes some 10 ms at most; past GPU_SHOWN_WAIT_MS the
	 * submission goes on all the same, as before -- a compressed frame, which the display reads itself, is waited for
	 * longer (GPU_PACKED_WAIT_MS).
	 */
	for (uint32_t waited = 0, packed = 0; waited < (packed != 0 ? GPU_PACKED_WAIT_MS : GPU_SHOWN_WAIT_MS) * 10; waited++) {
		bool reading = false;
		const MiniIOSurface * shown = NULL;     /* (compared only, once the lock is let go) */

		for (uint32_t i = 0; i < request->nr_bos && !reading; i++) {
			uint32_t flags = bos[i].flags;

			if ((flags & (MSM_SUBMIT_BO_READ | MSM_SUBMIT_BO_WRITE)) == MSM_SUBMIT_BO_READ) {
				continue;
			}
			struct gpu_buffer * b = buffer(bos[i].handle);
			reading = b != NULL && b->surface != NULL && b->surface->shownReading != 0;
			packed = reading && b->surface->ubwcPitch != 0;
			shown = reading ? b->surface : NULL;
		}
		if (waited == 0) {
			for (uint32_t i = 0; i < request->nr_bos; i++) {
				struct gpu_buffer * b = (bos[i].flags & MSM_SUBMIT_BO_WRITE) != 0 ? buffer(bos[i].handle) : NULL;

				if (b != NULL && b->surface != NULL && b->surface->ubwcPitch != 0) {
					hakios_fb_frame_event(reading ? 'D' : 'd', b->surface->sid, bos[i].flags);
				}
			}
		}
		if (!reading) {
			break;
		}
		if (waited == 1) {
			gGPUStat.shownWaits++;
		}
		hakios_gpu_packed_waits[0] += packed && waited == GPU_SHOWN_WAIT_MS * 10;
		hakios_gpu_packed_waits[1] += packed && waited == GPU_PACKED_WAIT_MS * 10 - 1;
		IOLockUnlock(gGPULock);
		if (waited != 0) {
			delay_for_interval(100, NSEC_PER_USEC);
		}
		hakios_display_poll_settle();
		if (waited % 20 == 19) {
			hakios_fb_drawn_into(shown);    /* (some 2 ms and nothing took its place: is anything going to?) */
		}
		IOLockLock(gGPULock);
	}
	if (gGPUFairMs != 0 && fYields && !fNoFair && fLastFence != 0 && !hakios_gpu_done(fLastFence)) {
		uint64_t waited = mach_absolute_time();

		(void)gpuWait(fLastFence, gGPUFairMs);
		gGPUFairWaits++;
		gGPUFairWaited += mach_absolute_time() - waited;
	}
	if (fYields) {
		turnWait(request, bos);
	}
	/*
	 * The GPU reads memory and writes memory. What this processor's cache holds of an IOSurface
	 * (somebody has written it, or has read it, as the display's driver does, and the GPU is to
	 * draw into it again) goes out of the cache now: when the surface is said to have changed
	 * (its seed: who writes one is to lock it, and so does a program that has had the GPU draw
	 * into one: userland/src/eagl.c), and in any case once in a few milliseconds, which is once
	 * a frame and not once a submission: not everybody who draws into a surface says so (an
	 * application drawing a picture that is on the screen meanwhile). A surface this program
	 * has mapped, every time. The buffers made here need none of that, unless they are
	 * ordinary memory (gpu_cached=1).
	 *
	 * With gpu_push_track (the default), a surface of our own memory goes by none of that: the
	 * pmap says which of its pages a program has read or written since the last push, and only
	 * those go out (pushTouched()). Nobody can write one without the pmap seeing it, locked or
	 * not; the kernel's own reads are the kernel's to deal with (MiniIOSurfaceForProcessors()).
	 */
	began = mach_absolute_time();
	nanoseconds_to_absolutetime(GPU_PUSH_AGAIN_MS * NSEC_PER_MSEC, &again);
	if (++fFlushes == 0) {
		fFlushes = 1;
	}
	for (uint32_t i = 0; i < request->nr_bos; i++) {
		struct gpu_buffer * b = buffer(bos[i].handle);

		/*
		 * (a buffer named again in the same submission is not pushed out again: one 256 MB buffer of the program's own named
		 * 8192 times would be 2 TB pushed out of the cache, with the lock every program's GPU work waits for held all along)
		 */
		if (b == NULL || (bos[i].flags & GPU_SUBMIT_BO_TRACK) || b->flushed == fFlushes ||
		    (b->kernel == NULL && !b->client)) {
			continue;
		}
		b->flushed = fFlushes;
		if (b->surface != NULL) {
			MiniIOSurface * s = b->surface;
			uint32_t seed = s->shared()->seed;
			unsigned reason;

			/* a snapshot of its maker's memory (MiniIOSurface.h): taken again only when the maker has written the
			 * surface under a lock since, and then out of the cache; never merely because time has passed, which
			 * would copy whatever the maker has drawn into that memory since */
			if (s->snapshot != NULL && b->memory == s->snapshot) {
				if (!s->refreshSnapshot()) {
					continue;
				}
				b->seed = s->snapshotSeed;
				b->pushed = began;
				reason = GPU_PUSH_SEED;
			} else if (b->pages != NULL && pushTouched(b, began)) {
				continue;               /* (gpu_push_track: what programs touched, and nothing else, is out) */
			} else if (seed == b->seed && !b->seen && began - b->pushed < again) {
				continue;
			} else {
				reason = seed != b->seed ? (b->pushed == 0 ? GPU_PUSH_FIRST : GPU_PUSH_SEED) :
				    b->seen ? GPU_PUSH_SEEN : GPU_PUSH_AGE;
				b->seed = seed;
				b->pushed = began;
			}
			gpuPushCounted(s->maker, reason, b->flushSize ? b->flushSize : b->size);
		} else if (b->coherent) {
			continue;               /* (what the program wrote, the GPU finds; the barrier below puts it before the submission) */
		} else if (b->client) {
			/* the client's own pages are ordinary memory: out of the cache every time, by their physical addresses */
			for (uint64_t offset = 0; offset < b->size;) {
				IOByteCount length = 0;
				addr64_t phys = b->memory->getPhysicalSegment(offset, &length, kIOMemoryMapperNone);

				if (phys == 0 || length == 0) {
					break;
				}
				length = MIN(length, b->size - offset);
				flush_dcache64(phys, (unsigned) length, TRUE);
				offset += length;
			}
			gGPUStat.flushed += b->size;
			continue;
		} else if (!(b->flags & GPU_BUFFER_HOST) && (!b->seen || !gGPUCached)) {
			continue;               /* (a kHakiosHost buffer is the program's cached memory: pushed out every time) */
		}
		hakios_gpu_to_memory(b->kernel, b->flushSize ? b->flushSize : b->size);
		gGPUStat.flushed += b->flushSize ? b->flushSize : b->size;
	}
	hakios_gpu_to_memory(NULL, 0);                 /* (and what was written last is in memory: a barrier) */
	gGPUStat.flushing += mach_absolute_time() - began;
	gGPUStat.buffers += request->nr_bos;
	for (uint32_t i = 0; i < request->nr_cmds; i++) {
		struct gpu_buffer * b = cmds[i].submit_idx < request->nr_bos ? buffer(bos[cmds[i].submit_idx].handle) : NULL;

		if (cmds[i].type != MSM_SUBMIT_CMD_BUF) {
			continue;                               /* the other kinds are for a GPU shared between address spaces */
		}
		/*
		 * (and no more words than an indirect buffer's size field holds, 20 bits: the ring takes the count as it is, and
		 * the GPU would run it modulo 2^20 -- draws dropped, or a packet cut in two and the rest read as commands)
		 */
		if (b == NULL || cmds[i].nr_relocs != 0 || (cmds[i].size & 3) || (cmds[i].submit_offset & 3) ||
		    (uint64_t) cmds[i].submit_offset + cmds[i].size > b->size || cmds[i].size / 4 > GPU_IB_WORDS_MOST) {
			if (gpuRefusalSaid()) {
				IOLog("HakiosGPU: command buffer %u of a submission: buffer %u, offset %u, %u bytes, %u relocations: not taken\n",
				    i, cmds[i].submit_idx, cmds[i].submit_offset, cmds[i].size, cmds[i].nr_relocs);
			}
			IOLockUnlock(gGPULock);
			goto out;
		}
		addresses[count] = b->address + cmds[i].submit_offset;
		words[count++] = cmds[i].size / 4;
	}
	if (count == 0) {
		/* (every one of another kind: nothing for this GPU to run, and nothing to say it ran) */
		if (gpuRefusalSaid()) {
			IOLog("HakiosGPU: a submission of %u command buffers, none of them for this GPU: not taken\n", request->nr_cmds);
		}
		IOLockUnlock(gGPULock);
		goto out;
	}
	request->fence = hakios_gpu_submit(addresses, words, count);
	gpuPowerSubmitted();
	/*
	 * The ring is full and the core is not reading it: it has stopped. With gpu_recover=1 it is
	 * reset and given this submission again -- after a reset the ring is empty, so there is
	 * room for it. (A wait of a second or more notices a stopped core first, as a rule; this is
	 * for a program that submits without waiting.)
	 */
	if (request->fence == 0 && !gGPUReported) {
		hakios_gpu_report("the ring is full");
		gpuSayWhose();
		gGPUReported = !hakios_gpu_recover();
		if (!gGPUReported) {
			request->fence = hakios_gpu_submit(addresses, words, count);
		}
	}
	/* (after the submission given again, too: clientClose() and gpu_fair_ms wait for this one) */
	fLastFence = request->fence != 0 ? request->fence : fLastFence;
	hakios_gpu_sent_by(request->fence, fYields ? GPU_SENT_PROGRAM : GPU_SENT_WINDOW_SERVER);
	if (fYields && proc_get_effective_task_policy(fTask, IMP_TASK_POLICY_ROLE) == TASK_FOREGROUND_APPLICATION) {
		hakios_gpu_front_sent(request->fence);
	}
	if (hakios_frame_times && request->fence != 0) {
		hakios_frame_times_given(request->fence, entered, fName);
	}
	if (!fYields && request->fence != 0) {
		uint64_t refresh;

		nanoseconds_to_absolutetime(NSEC_PER_SEC / 120, &refresh);
		adreno_turn_frame(&gGPUTurn, mach_absolute_time(), refresh);
		IOLockWakeup(gGPULock, &gGPUTurn, false);
	}
	if (gpu_log && request->fence != 0) {
		/* "tl: Q FENCE at US: N buffers, B of 4 MB or more, W words of commands": what was given (tl: q: what it took) */
		uint32_t big = 0, all_words = 0;
		uint64_t ns;

		for (uint32_t i = 0; i < request->nr_bos; i++) {
			struct gpu_buffer * b = buffer(bos[i].handle);

			big += b != NULL && b->size >= (4u << 20);
		}
		for (uint32_t i = 0; i < count; i++) {
			all_words += words[i];
		}
		absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
		hakios_tl("tl: Q %u at %llu: %u buffers, %u big, %u words\n", request->fence, ns / 1000, request->nr_bos, big, all_words);
	}
	if (request->flags & MSM_SUBMIT_FENCE_FD_OUT) {
		request->fence_fd = -1;
	}
	/*
	 * The surfaces named are being drawn into, or read, until this submission is done: the
	 * display's driver waits for that before it puts one on the panel (MiniIOSurfaceDrawn()).
	 * A surface's "drawn" mark is the last submission that WRITES it, where the client says
	 * which (arcturus-engine does: an attachment or a copy's destination is written, a texture read).
	 * Marked by a read too, a surface that a later submission only read looked drawn again when
	 * it was swapped before its own frame's submission had come (show() waits for a newer mark
	 * only when there is none), and the panel showed a picture some frames old: a dismissed alert
	 * back for one frame. freedreno names every buffer for reading and writing alike, and a buffer
	 * with neither flag is taken as written, as before.
	 */
	for (uint32_t i = 0; request->fence != 0 && i < request->nr_bos; i++) {
		struct gpu_buffer * b = buffer(bos[i].handle);
		uint32_t flags = bos[i].flags;

		if (b != NULL) {
			b->fence = request->fence;
			if (b->surface != NULL && ((flags & (MSM_SUBMIT_BO_WRITE | GPU_SUBMIT_BO_TRACK)) != 0 ||
			    (flags & (MSM_SUBMIT_BO_READ | MSM_SUBMIT_BO_WRITE)) == 0)) {
				b->surface->programDrew = fYields;
				b->surface->drawn = request->fence;
				if (b->surface->parent != NULL) {
					b->surface->parent->drawn = request->fence;
				}
				if (b->surface->ubwcPitch != 0) {
					hakios_fb_frame_event('g', b->surface->sid, request->fence);
				}
			} else if (b->surface != NULL && !fYields && hakios_gpu_dcvs_policy != 0 && gpuAppSized(b->surface)) {
				hakios_gpu_app_frame(b->surface->drawn);        /* (a program's picture, put into this frame) */
			}
		}
	}
	reap();
	if (fSubmits++ < 4) {
		/* (addresses and words are only set up to `count`: with no command buffer among the commands, the first would be stack garbage) */
		IOLog("HakiosGPU: submission %u: %u command buffers, the first at %#llx, %u words\n", request->fence, count,
		    count != 0 ? addresses[0] : 0ull, count != 0 ? words[0] : 0u);
	}
	/* every five seconds in which something was submitted: how much, and what it cost here */
	gGPUStat.submissions++;
	gGPUStat.commands += count;
	if (gGPUStat.since == 0) {
		gGPUStat.since = began;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - gGPUStat.since, &nanos);
	if (nanos >= 5 * NSEC_PER_SEC) {
		uint64_t flushing, waiting, taking, worked;
		uint32_t timed, by[7];

		absolutetime_to_nanoseconds(gGPUStat.flushing, &flushing);
		absolutetime_to_nanoseconds(gGPUStat.waiting, &waiting);
		absolutetime_to_nanoseconds(gGPUStat.taking, &taking);
		hakios_gpu_worked(&worked, &timed, by);
		uint64_t making;

		absolutetime_to_nanoseconds(gGPUStat.making, &making);
		IOLog("HakiosGPU: buffers: %u made in %llu us each, %u kept ones given again (%llu MB kept)\n", gGPUStat.made,
		    gGPUStat.made ? making / NSEC_PER_USEC / gGPUStat.made : 0, gGPUStat.given_again, fKeptBytes >> 20);
		IOLog("HakiosGPU: %u submissions in %llu ms: %u command buffers and %u buffers named, %llu KB out of the cache "
		    "in %llu us a submission; the GPU worked %llu us on each of %u (%u under 0.1 ms, %u under 0.25, %u under 0.5, "
		    "%u under 1, %u under 2, %u under 4, %u longer; %llu ms in all); %u waits of %llu us, %u over before they "
		    "began; %u IOSurfaces taken as buffers in %llu us each; %u buffers, %llu MB; %u submissions waited for the display's "
		    "copy of a surface they draw into\n",
		    gGPUStat.submissions, nanos / NSEC_PER_MSEC, gGPUStat.commands, gGPUStat.buffers,
		    (gGPUStat.flushed >> 10) / gGPUStat.submissions, flushing / NSEC_PER_USEC / gGPUStat.submissions,
		    timed ? worked / timed : 0, timed, by[0], by[1], by[2], by[3], by[4], by[5], by[6], worked / 1000,
		    gGPUStat.waits, gGPUStat.waits ? waiting / NSEC_PER_USEC / gGPUStat.waits : 0, gGPUStat.over,
		    gGPUStat.surfaces, gGPUStat.surfaces ? taking / NSEC_PER_USEC / gGPUStat.surfaces : 0, fBufferCount,
		    fBufferBytes >> 20, gGPUStat.shownWaits);
		{
			/* surfaces out of the cache, by maker and why (UI-PERF-PLAN.md task 17) */
			char line[640];
			size_t n = 0;
			uint64_t rearming;

			absolutetime_to_nanoseconds(gGPUStat.rearming, &rearming);
			for (unsigned i = 0; i <= GPU_PUSH_MAKERS && n < sizeof(line); i++) {
				const uint64_t * by = gGPUStat.makers[i].by;

				if (by[0] + by[1] + by[2] + by[3] + by[4] == 0) {
					continue;
				}
				n += (size_t) snprintf(line + n, sizeof(line) - n, "%s%s %llu/%llu/%llu/%llu/%llu", n ? ", " : "",
				    i < GPU_PUSH_MAKERS ? gGPUStat.makers[i].name : "others", by[GPU_PUSH_SEED] >> 10,
				    by[GPU_PUSH_FIRST] >> 10, by[GPU_PUSH_TOUCHED] >> 10, by[GPU_PUSH_SEEN] >> 10, by[GPU_PUSH_AGE] >> 10);
			}
			IOLog("HakiosGPU: surfaces out of the cache, KB by maker (seed/first/touched/mapped/age): %s; gpu_push_track=%u: "
			    "%llu KB a submission nobody had touched left alone, %u pages watched again in %llu us, %u surfaces the pmap "
			    "would not watch\n", n ? line : "none", gGPUPushTrack, (gGPUStat.untouched >> 10) / gGPUStat.submissions,
			    gGPUStat.rearmed, rearming / NSEC_PER_USEC, gGPUStat.refused);
		}
		if (gGPUFairMs != 0) {
			uint64_t waited;

			absolutetime_to_nanoseconds(gGPUFairWaited, &waited);
			IOLog("HakiosGPU: %llu submissions waited for their program's last first (gpu_fair_ms=%u), %llu us each\n",
			    gGPUFairWaits, gGPUFairMs, gGPUFairWaits ? waited / 1000 / gGPUFairWaits : 0);
			gGPUFairWaits = gGPUFairWaited = 0;
		}
		if (gGPUTurnWaits != 0) {
			uint64_t waited;

			absolutetime_to_nanoseconds(gGPUTurnWaited, &waited);
			IOLog("HakiosGPU: %u submissions waited for the window server's frame (gpu_turn_us=%u), %llu us each; %u of them "
			    "for none\n", gGPUTurnWaits, hakios_gpu_turn_us, waited / 1000 / gGPUTurnWaits, gGPUTurnMissed);
			gGPUTurnWaits = gGPUTurnMissed = 0;
			gGPUTurnWaited = 0;
		}
		{
			char line[256];

			hakios_gpu_window_server(line, sizeof(line));
			if (line[0] != 0) {
				IOLog("HakiosGPU: window server: %s\n", line);
			}
			hakios_gpu_deadline_line(line, sizeof(line));
			if (line[0] != 0) {
				IOLog("HakiosGPU: speed by deadline: %s\n", line);
			}
		}
		if (gpu_va != 0) {
			/*
			 * The address space itself, because nothing else said anything about it: what
			 * argument buffers and heaps are built on is that this allocator holds, and
			 * "lost" and "refused" are the two ways it stops holding (bsd/dev/
			 * board/adreno.c, hakios_gpu_address_free).
			 */
			uint64_t used, largest, lost;
			uint32_t live, refused;
			unsigned holes, most;

			hakios_gpu_space(&used, &live, &largest, &holes, &most, &lost, &refused);
			IOLog("HakiosGPU: addresses: %llu MB in %u buffers, longest run free %llu MB, %u holes "
			    "(%u at most, of 1024), %llu KB lost, %u allocations refused\n", used >> 20, live,
			    largest >> 20, holes, most, lost >> 10, refused);
		}
		bzero(&gGPUStat, sizeof(gGPUStat));
	}
	IOLockUnlock(gGPULock);
	ret = request->fence != 0 ? kIOReturnSuccess : kIOReturnTimeout;
out:
	if (bos != NULL) {
		IODelete(bos, struct msm_gem_submit_bo, request->nr_bos);
	}
	if (cmds != NULL) {
		IODelete(cmds, struct msm_gem_submit_cmd, request->nr_cmds);
	}
	return ret;
}

/*
 * Pixels of the caller's (32 bits each, blue first) copied to the panel: for a test to show what it has drawn.
 *
 * Only for root (the tests run as root, from launchd's demo job): any other program could paint what it liked over
 * every other's on the panel -- a password prompt, say -- and have the kernel take as much memory as it asked for each
 * time. And no more of the picture is taken in than the panel shows: the rows and columns past its edges, which
 * MiniIOMobileFramebufferShow() would cut off, are not copied in at all.
 */
IOReturn
HakiosGPUUserClient::show(const struct hakios_show * request)
{
	uint32_t panelWidth = 0, panelHeight = 0, columns, rows;
	uint64_t size;
	uint8_t * pixels;
	IOReturn ret = kIOReturnSuccess;

	if (request->width == 0 || request->width > 4096 || request->height == 0 || request->height > 4096 ||
	    request->rowBytes < 4 * request->width) {
		return kIOReturnBadArgument;
	}
	if (clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess) {
		static uint32_t said;

		if (said++ < 4) {
			char name[32] = "?";

			proc_name(proc_selfpid(), name, sizeof(name));
			IOLog("HakiosGPU: %s[%d] asks to put pixels on the panel and is not root: refused\n", name, proc_selfpid());
		}
		return kIOReturnNotPrivileged;
	}
	MiniIOMobileFramebufferPanel(&panelWidth, &panelHeight);
	if (panelWidth == 0 || panelHeight == 0) {
		return kIOReturnSuccess;                /* (no panel to show it on: nothing is shown, as before) */
	}
	columns = MIN(request->width, panelWidth);
	rows = MIN(request->height, panelHeight);
	size = (uint64_t) columns * 4 * rows;           /* (at most the panel's own size) */
	pixels = (uint8_t *) IOMallocData(size);
	if (pixels == NULL) {
		return kIOReturnNoMemory;
	}
	if (request->rowBytes == 4 * columns) {
		/* (rows that follow each other without a gap: all of them at once) */
		if (copyin((user_addr_t) request->pixels, pixels, size) != 0) {
			ret = kIOReturnVMError;
		}
	} else {
		for (uint32_t y = 0; y < rows && ret == kIOReturnSuccess; y++) {
			if (copyin((user_addr_t) (request->pixels + (uint64_t) y * request->rowBytes), pixels + (size_t) y * columns * 4,
			    (size_t) columns * 4) != 0) {
				ret = kIOReturnVMError;
			}
		}
	}
	if (ret == kIOReturnSuccess) {
		MiniIOMobileFramebufferShow(pixels, columns, rows, columns * 4);
	}
	IOFreeData(pixels, size);
	return ret;
}

IOReturn
HakiosGPUUserClient::clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory)
{
	struct gpu_buffer * b;
	IOReturn ret = kIOReturnBadArgument;

	IOLockLock(gGPULock);
	b = fClosed ? NULL : buffer(type);
	if (b != NULL) {
		b->memory->retain();
		b->seen = true;
		*memory = b->memory;
		*options = 0;
		ret = kIOReturnSuccess;
	}
	IOLockUnlock(gGPULock);
	return ret;
}

IOReturn
HakiosGPUUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	union {
		struct msm_param param;
		struct msm_gem_new gemNew;
		struct msm_gem_info gemInfo;
		struct msm_gem_cpu_prep cpuPrep;
		struct msm_gem_submit submit;
		struct msm_wait_fence waitFence;
		struct msm_gem_madvise madvise;
		struct msm_submitqueue queue;
		struct msm_submitqueue_query query;
		struct drm_gem_close close;
		struct hakios_surface surface;
		struct hakios_surface_written written;
		struct hakios_host host;
		struct hakios_user_memory user;
		struct hakios_show show;
		struct hakios_worked worked;
		struct hakios_boot_progress progress;
	} r;
	size_t size = args->structureInputSize;
	struct gpu_buffer * b;
	IOReturn ret = kIOReturnSuccess;
	uint64_t zero = 0, patience, waitBegan;

	if (args->structureInput == NULL || size > sizeof(r) || fBuffers == NULL) {
		return kIOReturnBadArgument;
	}
	if (fClosed) {
		/* (its buffers were all given back. Read without the lock, this is only the quick answer: a call that passed it as
		 * the client closed is refused under the lock, where a buffer would go into the table: newBuffer, gemNew) */
		return kIOReturnNotOpen;
	}
	if (!hakios_gpu_ready() && selector != kHakiosShow) {
		return kIOReturnNotReady;                       /* given back: the run is ending */
	}
	bzero(&r, sizeof(r));
	memcpy(&r, args->structureInput, size);

	switch (selector) {
	case kMsmGetParam:
		ret = hakios_gpu_parameter(r.param.param, &r.param.value) ? kIOReturnSuccess : kIOReturnBadArgument;
		break;
	case kMsmSetParam:                              /* the program's name, for Linux's lists of who uses the GPU */
	case kMsmGemCpuFini:
	case kMsmSubmitQueueClose:
		break;
	case kMsmGemNew:
		ret = gemNew(&r.gemNew);
		break;
	case kMsmGemInfo:
		ret = gemInfo(&r.gemInfo);
		break;
	case kMsmGemCpuPrep:                            /* is the GPU done with a buffer: with every submission that named it */
		/*
		 * (with all the GPU had been given, before: anybody's -- a widget's wait for its own buffer waited for the wallpaper's
		 * 40-55 ms frames too. A surface's last submission may be another program's: the later of the two.)
		 */
		waitBegan = mach_absolute_time();
		IOLockLock(gGPULock);
		patience = (r.cpuPrep.op & MSM_PREP_NOSYNC) ? 0 : millisecondsUntil(&r.cpuPrep.timeout);
		{
			struct gpu_buffer * b = buffer(r.cpuPrep.handle);
			uint32_t fence = b != NULL ? b->fence : hakios_gpu_last();
			bool done;

			if (b != NULL && b->surface != NULL && (int32_t)(b->surface->whose()->drawn - fence) > 0) {
				fence = b->surface->whose()->drawn;
			}
			done = gpuWait(fence, patience);
			if (!done) {
				ret = kIOReturnBusy;
				if (patience == 0 && !(r.cpuPrep.op & MSM_PREP_NOSYNC)) {
					waitOver(&r.cpuPrep.timeout, fence);
				}
			}
		}
		IOLockUnlock(gGPULock);
		slowWait("cpu-prep", waitBegan);
		break;
	case kMsmGemSubmit:
		ret = submit(&r.submit);
		break;
	case kMsmWaitFence:
		waitBegan = mach_absolute_time();
		IOLockLock(gGPULock);
		/* a fence that was never issued is never done: refuse it, so that waiting for it cannot make gpuWait() declare the GPU dead for every client */
		if ((int32_t)(r.waitFence.fence - hakios_gpu_last()) > 0) {
			IOLockUnlock(gGPULock);
			ret = kIOReturnBadArgument;
			break;
		}
		patience = millisecondsUntil(&r.waitFence.timeout);
		if (!gpuWait(r.waitFence.fence, patience)) {
			ret = kIOReturnTimeout;
			if (patience == 0) {
				waitOver(&r.waitFence.timeout, r.waitFence.fence);
			}
		}
		IOLockUnlock(gGPULock);
		slowWait("fence", waitBegan);
		break;
	case kMsmGemMadvise:
		r.madvise.retained = 1;
		break;
	case kMsmSubmitQueueNew:
		r.queue.id = ++fNextQueue;
		break;
	case kMsmSubmitQueueQuery:                      /* how often the GPU has faulted on this client's commands */
		if (r.query.data != 0 && r.query.len >= sizeof(zero)) {
			copyout(&zero, (user_addr_t) r.query.data, sizeof(zero));
		}
		break;
	case kDrmGemClose:
		IOLockLock(gGPULock);
		b = buffer(r.close.handle);
		if (b == NULL) {
			ret = kIOReturnBadArgument;
		} else {
			freeBuffer(b);
			reap();
		}
		IOLockUnlock(gGPULock);
		break;
	case kHakiosGPUWorked:
		/*
		 * Under gGPULock because hakios_gpu_worked() calls gpu_times(), which reads the
		 * scratch page and advances the same counters the submit path advances -- and
		 * submit() holds this lock while it does exactly that. The output goes back
		 * through the common copy at the end of this method, so a caller that passes a
		 * struct of this size in gets it filled on the way out; one that passes fewer
		 * bytes gets as many as it asked for, and the rest of the numbers are lost with
		 * the reset, which is the one way to misuse this request.
		 */
		IOLockLock(gGPULock);
		hakios_gpu_worked(&r.worked.microseconds, &r.worked.submissions, r.worked.by);
		IOLockUnlock(gGPULock);
		break;
	case kHakiosSurface: {
		static uint32_t said;
		uint32_t asked = r.surface.handle;

		ret = surfaceBuffer(&r.surface);
		/* (the first few, and every refusal of the first forty: which surfaces a program could not have) */
		if (said < 40 && (ret != kIOReturnSuccess || said < 12)) {
			said++;
			IOLog("HakiosGPU: surface %u%s for pid %d: %#x (%ux%u '%c%c%c%c', %u a row, offset %u, %llu bytes)\n",
			    r.surface.surface, asked == kHakiosDescribe ? " described" : "", proc_selfpid(), ret, r.surface.width,
			    r.surface.height, (char) (r.surface.pixelFormat >> 24), (char) (r.surface.pixelFormat >> 16),
			    (char) (r.surface.pixelFormat >> 8), (char) r.surface.pixelFormat, r.surface.rowBytes,
			    r.surface.offset, r.surface.size);
		}
		break;
	}
	case kHakiosSurfaceWritten: {
		MiniIOSurface * s = MiniIOSurfaceCopy(r.written.surface);

		if (s == NULL) {
			ret = kIOReturnNotFound;
			break;
		}
		r.written.written = s->drawn;
		MiniIOSurfaceDrop(s);
		break;
	}
	case kHakiosShow:
		ret = show(&r.show);
		break;
	case kHakiosBootProgress:
		hakios_boot_progress(r.progress.done, r.progress.expected);
		break;
	case kHakiosHost:
		ret = hostBuffer(&r.host);
		break;
	case kHakiosUserMemory:
		ret = userBuffer(&r.user);
		break;
	default:
		if (gpuRefusalSaid()) {
			IOLog("HakiosGPU: request %#x (%zu bytes) is not known here\n", selector, size);
		}
		ret = kIOReturnUnsupported;
		break;
	}
	if (ret == kIOReturnSuccess && args->structureOutput != NULL) {
		if (args->structureOutputSize > size) {
			args->structureOutputSize = (uint32_t) size;
		}
		memcpy(args->structureOutput, &r, args->structureOutputSize);
	}
	return ret;
}
