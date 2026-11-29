/*
 * caar_test: how long one widget snapshot (a keyed archive of CALayers, chrono's snapshot-cache/.../*.snapshot) takes to
 * unarchive, as SpringBoard does it (CHUISWidgetHostViewController, "Create caar snapshot view") when a home-screen
 * widget goes static. UI-PERF-PLAN.md Task 23.
 *
 *   caar_test FILE [COUNT [prof] [pri=N]]   COUNT decodes (default 20): each one's milliseconds, the layers and images found;
 *                                   prof: the decodes after the first sampled, the hottest symbols (self, inclusive);
 *                                   pri=N: at priority N (47 default, SpringBoard's main thread's; 50 up: the prime core)
 *   caar_test clock THREADS [pri=N]   that many threads' effective clock, slice by slice
 */
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <sys/resource.h>

/* (prof: the main thread sampled every 500 us while it decodes; each sample's frames by symbol, inclusive and self) */
static double now_ms(void);
static int ui_priority(void);
#define SLOTS 4096
static struct {
	char name[160];
	unsigned self, incl, seen;
} syms[SLOTS];
static volatile bool sampling;
static thread_act_t main_thread;
static unsigned samples;

static unsigned
sym_slot(uintptr_t pc)
{
	Dl_info info;
	char name[160];
	if (dladdr((void *)pc, &info) && info.dli_sname != NULL) {
		const char *image = info.dli_fname ? strrchr(info.dli_fname, '/') : NULL;
		snprintf(name, sizeof(name), "[%s] %s", image ? image + 1 : "?", info.dli_sname);
	} else if (dladdr((void *)pc, &info) && info.dli_fname != NULL) {
		snprintf(name, sizeof(name), "[%s] +0x%lx", strrchr(info.dli_fname, '/') + 1, (unsigned long)(pc - (uintptr_t)info.dli_fbase));
	} else {
		snprintf(name, sizeof(name), "0x%lx", (unsigned long)pc);
	}
	unsigned h = 5381;
	for (const char *p = name; *p; p++) {
		h = h * 33 + (unsigned char)*p;
	}
	for (unsigned i = 0; i < SLOTS; i++) {
		unsigned s = (h + i) % SLOTS;
		if (syms[s].name[0] == 0) {
			strlcpy(syms[s].name, name, sizeof(syms[s].name));
			return s;
		}
		if (strcmp(syms[s].name, name) == 0) {
			return s;
		}
	}
	return 0;
}

static void *
sampler(void *unused)
{
	(void)unused;
	static unsigned stamp;
	/* (a spin, not usleep: a sleeping sampler woke about every 100 ms) */
	ui_priority();
	double next = now_ms();
	while (sampling) {
		next += 0.5;
		while (now_ms() < next) {
		}
		if (thread_suspend(main_thread) != KERN_SUCCESS) {
			continue;
		}
		arm_thread_state64_t st;
		mach_msg_type_number_t n = ARM_THREAD_STATE64_COUNT;
		uintptr_t pcs[128];
		int depth = 0;
		if (thread_get_state(main_thread, ARM_THREAD_STATE64, (thread_state_t)&st, &n) == KERN_SUCCESS) {
			pcs[depth++] = (uintptr_t)arm_thread_state64_get_pc(st) & 0x0000007fffffffffULL;
			pcs[depth++] = (uintptr_t)arm_thread_state64_get_lr(st) & 0x0000007fffffffffULL;
			uintptr_t fp = (uintptr_t)arm_thread_state64_get_fp(st);
			while (fp != 0 && (fp & 7) == 0 && depth < 128) {
				uintptr_t *frame = (uintptr_t *)fp;
				uintptr_t ret = frame[1] & 0x0000007fffffffffULL;
				if (ret == 0) {
					break;
				}
				pcs[depth++] = ret;
				if (frame[0] <= fp) {
					break;
				}
				fp = frame[0];
			}
		}
		thread_resume(main_thread);
		if (depth == 0) {
			continue;
		}
		samples++;
		stamp++;
		for (int i = 0; i < depth; i++) {
			unsigned s = sym_slot(pcs[i] - (i ? 4 : 0));
			if (i == 0) {
				syms[s].self++;
			}
			if (syms[s].seen != stamp) {
				syms[s].seen = stamp;
				syms[s].incl++;
			}
		}
	}
	return NULL;
}

static int
by_incl(const void *a, const void *b)
{
	return (int)syms[*(const unsigned *)b].incl - (int)syms[*(const unsigned *)a].incl;
}

static int
by_self(const void *a, const void *b)
{
	return (int)syms[*(const unsigned *)b].self - (int)syms[*(const unsigned *)a].self;
}

static void
prof_say(void)
{
	static unsigned order[SLOTS];
	unsigned used = 0;
	for (unsigned i = 0; i < SLOTS; i++) {
		if (syms[i].name[0]) {
			order[used++] = i;
		}
	}
	printf("prof: %u samples\n", samples);
	qsort(order, used, sizeof(order[0]), by_self);
	for (unsigned i = 0; i < used && i < 40; i++) {
		printf("prof self %u %s\n", syms[order[i]].self, syms[order[i]].name);
	}
	qsort(order, used, sizeof(order[0]), by_incl);
	for (unsigned i = 0; i < used && i < 80; i++) {
		printf("prof incl %u %s\n", syms[order[i]].incl, syms[order[i]].name);
	}
}

static double
now_ms(void)
{
	static mach_timebase_info_data_t tb;
	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	return (double)mach_absolute_time() * tb.numer / tb.denom / 1e6;
}

static long
faults(void)
{
	struct rusage ru;
	getrusage(RUSAGE_SELF, &ru);
	return ru.ru_minflt + ru.ru_majflt;
}

static double
cpu_ms(void)
{
	struct rusage ru;
	getrusage(RUSAGE_SELF, &ru);
	return ru.ru_utime.tv_sec * 1e3 + ru.ru_utime.tv_usec / 1e3 + ru.ru_stime.tv_sec * 1e3 + ru.ru_stime.tv_usec / 1e3;
}


/* user-interactive QoS, and if the task's clamp kept the thread under the user interface's band (sweetd's children
 * came out at 37), its precedence raised to 47 (31 + 16), where SpringBoard's main thread runs */
static int ui_pri = 47;         /* (pri=N: another; 50 and up is the prime core's band, prime_core_pri) */

static int
ui_priority(void)
{
	int qos = pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
	thread_precedence_policy_data_t precedence = { .importance = ui_pri - 31 };
	thread_act_t self = mach_thread_self();
	kern_return_t kr = thread_policy_set(self, THREAD_PRECEDENCE_POLICY, (thread_policy_t)&precedence,
	    THREAD_PRECEDENCE_POLICY_COUNT);
	struct thread_extended_info info;
	mach_msg_type_number_t ic = THREAD_EXTENDED_INFO_COUNT;
	int pri = -1;
	if (thread_info(self, THREAD_EXTENDED_INFO, (thread_info_t)&info, &ic) == KERN_SUCCESS) {
		pri = info.pth_curpri;
	}
	mach_port_deallocate(mach_task_self(), self);
	static bool said;
	if (!said) {
		said = true;
		printf("priority: qos %d, precedence %d, now %d\n", qos, kr, pri);
	}
	return pri;
}

#define CLOCK_THREADS 8
#define CLOCK_SLICES  60
static double clock_mhz[CLOCK_THREADS][CLOCK_SLICES];
static int clock_pri[CLOCK_THREADS];

static void *
clock_thread(void *arg)
{
	int me = (int)(intptr_t)arg;
	clock_pri[me] = ui_priority();
	uint64_t x = 0, n = 4000000;
	for (int s = 0; s < CLOCK_SLICES; s++) {
		double t0 = now_ms();
		for (uint64_t k = 0; k < n / 8; k++) {
			__asm__ volatile("add %0, %0, #1\n add %0, %0, #1\n add %0, %0, #1\n add %0, %0, #1\n"
			                 "add %0, %0, #1\n add %0, %0, #1\n add %0, %0, #1\n add %0, %0, #1" : "+r"(x));
		}
		clock_mhz[me][s] = (double)n / ((now_ms() - t0) * 1e3);
	}
	return NULL;
}

static void
walk(CALayer *layer, int *layers, int *images, size_t *pixels)
{
	(*layers)++;
	id contents = layer.contents;
	if (contents != nil) {
		(*images)++;
		if (CFGetTypeID((__bridge CFTypeRef)contents) == CGImageGetTypeID()) {
			CGImageRef image = (__bridge CGImageRef)contents;
			*pixels += CGImageGetWidth(image) * CGImageGetHeight(image);
		}
	}
	for (CALayer *sub in layer.sublayers) {
		walk(sub, layers, images, pixels);
	}
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		if (argc < 2) {
			fprintf(stderr, "usage: caar_test FILE [COUNT]\n");
			return 2;
		}
		int count = argc > 2 ? atoi(argv[2]) : 20;
		if (argc > 3 && strncmp(argv[argc - 1], "pri=", 4) == 0) {
			ui_pri = atoi(argv[argc - 1] + 4);
			argc--;
		}
		if (strcmp(argv[1], "clock") == 0) {
			/* clock THREADS: that many user-interactive threads each a chain of dependent adds (one a cycle), in
			 * slices of 4 M adds; every slice's effective MHz said, thread by thread */
			int threads = count > 0 && count <= CLOCK_THREADS ? count : 1;
			pthread_t t[CLOCK_THREADS];
			for (int i = 0; i < threads; i++) {
				pthread_create(&t[i], NULL, clock_thread, (void *)(intptr_t)i);
			}
			for (int i = 0; i < threads; i++) {
				pthread_join(t[i], NULL);
			}
			for (int i = 0; i < threads; i++) {
				printf("clock thread %d (priority %d):", i, clock_pri[i]);
				for (int s = 0; s < CLOCK_SLICES; s++) {
					printf(" %.0f", clock_mhz[i][s]);
				}
				printf("\n");
			}
			return 0;
		}
		NSData *data = [NSData dataWithContentsOfFile:@(argv[1])];
		if (data == nil) {
			fprintf(stderr, "caar_test: cannot read %s\n", argv[1]);
			return 1;
		}
		printf("caar_test: %lu bytes\n", (unsigned long)data.length);
		/* (as SpringBoard's main thread: user-interactive, which the scheduler keeps on the faster cores) */
		ui_priority();
		bool prof = argc > 3 && strcmp(argv[3], "prof") == 0;
		pthread_t thread;
		double total = 0, best = 1e9, cpu_total = 0;
		for (int i = 0; i < count; i++) {
			if (prof && i == 1) {
				main_thread = mach_thread_self();
				sampling = true;
				pthread_create(&thread, NULL, sampler, NULL);
			}
			@autoreleasepool {
				long f0 = faults();
				double c0 = cpu_ms(), t0 = now_ms();
				NSError *error = nil;
				NSKeyedUnarchiver *u = [[NSKeyedUnarchiver alloc] initForReadingFromData:data error:&error];
				u.requiresSecureCoding = NO;
				id root = [u decodeObjectForKey:NSKeyedArchiveRootObjectKey];
				[u finishDecoding];
				double t1 = now_ms(), c1 = cpu_ms();
				long f1 = faults();
				if (root == nil) {
					fprintf(stderr, "caar_test: nothing decoded (%s)\n", error.description.UTF8String);
					return 1;
				}
				CALayer *layer = [root isKindOfClass:[NSDictionary class]] ? ((NSDictionary *)root)[@"rootLayer"] : root;
				int layers = 0, images = 0;
				size_t pixels = 0;
				if ([layer isKindOfClass:[CALayer class]]) {
					walk(layer, &layers, &images, &pixels);
				}
				if (!prof || i < 3) {
					printf("decode %d: %.2f ms (cpu %.2f, %ld faults), root %s, %d layers, %d with contents, %zu image pixels\n", i,
					       t1 - t0, c1 - c0, f1 - f0, NSStringFromClass([root class]).UTF8String, layers, images, pixels);
				}
				total += t1 - t0;
				cpu_total += c1 - c0;
				if (t1 - t0 < best) {
					best = t1 - t0;
				}
			}
		}
		if (prof) {
			sampling = false;
			pthread_join(thread, NULL);
			prof_say();
		}
		printf("caar_test: %d decodes, mean %.2f ms (cpu %.2f), best %.2f ms\n", count, total / count, cpu_total / count, best);
	}
	return 0;
}
