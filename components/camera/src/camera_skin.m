/*
 * Where skin is in the camera's picture: Portrait's lights light a face by it. It is the system's own network for that (person,
 * skin, hair and what else there is in a picture: VisionCore's personsemantics-v7), run by the system's own engine.
 *
 * Not through Vision: that has it compiled by E5RT, which knows of no GPU for the chip this system takes the phone for, an A11, and
 * runs it on the CPU: 5 to 10 seconds for a picture. What E5RT compiles for that chip is a network of Espresso's older kind, though,
 * and that engine draws with Metal: the same network on the GPU gives the same mask. The network has no size of its own (it only
 * convolves): at 192 by 256, as large as Vision's for people sees a picture, it takes a tenth of a second, a quarter of what it
 * takes at its own 384 by 512, and finds the same skin.
 *
 * It is compiled once, for half a minute, and kept with the camera's caches; then loading it takes a second or two.
 */
#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>

#include "camera_skin.h"

#define NETWORK         @"/System/Library/PrivateFrameworks/VisionCore.framework/personsemantics-v7.bundle/personsemantics-v7.mil"
#define KEPT            @"/private/var/mobile/Library/Caches/com.hakios.camera/skin"
#define KEPT_BY_BUILD   @"com.apple.e5rt.e5bundlecache"         /* E5RT's own folder in it, with one for each build of the system */
#define COMPILED        @"main_classic_cpu/model.espresso.net"
#define PICTURE_NAME    "image"
#define SKIN_NAME       "skin_classic_cpu"

/* Espresso's */
#define ENGINE_METAL    5
#define STORAGE_FLOAT16 0x10010
#define STORAGE_FLOAT32 0x10020
#define BIND_OUTPUT     0x20000
#define BIND_MEMORY     0x10000
#define FORMAT_PLANES   0x10000
struct network {
	void    *plan;
	long    index;
};
struct buffer {
	void    *data, *reserved;
	size_t  dim[4], stride[4];
	size_t  width, height, channels, batch, sequence;
	size_t  stride_width, stride_height, stride_channels, stride_batch, stride_sequence;
	int     storage;
};
static struct {
	void *(*create_context)(int engine, int device);
	void (*context_destroy)(void *context);
	void *(*create_plan)(void *context, int options);
	void (*plan_destroy)(void *plan);
	int (*plan_add_network)(void *plan, const char *path, int storage, struct network *made);
	int (*plan_build)(void *plan);
	int (*plan_build_clean)(void *plan);
	int (*plan_execute_sync)(void *plan);
	int (*network_declare_output)(struct network, const char *name);
	int (*network_bind_buffer)(struct network, const char *name, struct buffer *, int mode, int memory, int format);
	int (*network_bind_cvpixelbuffer)(struct network, const char *name, void *none, CVPixelBufferRef);
	int (*network_change_input_blob_shapes_seq_rank)(struct network, int count, const char **names, int *width, int *height, int *channels,
	    int *batch, int *sequence, int *rank);
} espresso;
/* E5RT's compiler: each returns 0, or what is wrong */
#define TYPES_CPU       1
static struct {
	int (*config_options_create)(void **made);
	int (*config_options_set_cache_bundle_location)(void *options, const char *path);
	int (*config_options_release)(void **options);
	int (*create_with_config)(void **made, void *options);
	int (*release)(void **compiler);
	int (*options_create)(void **made);
	int (*options_set_compute_device_types_mask)(void *options, uint64_t types);
	int (*options_release)(void **options);
	int (*compile)(void *compiler, const char *path, void *options, void **library);
} compiler;
static int (*library_release)(void **library);

/* The network as it is loaded, for pictures of WIDE by HIGH; the thread that made it ready is through once `ready' says so */
static struct {
	void            *context;
	struct network  network;
	struct buffer   skin;
	int             wide, high;
} loaded;
static atomic_int ready;
enum { NOT_ASKED, MADE_READY, READY, NOT_TO_BE_HAD };

static double
ms_since(uint64_t from)
{
	return (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - from) / 1e6;
}

static bool
find_calls(void)
{
	void *e = dlopen("/System/Library/PrivateFrameworks/Espresso.framework/Espresso", RTLD_LAZY);
	bool all = e != NULL;

#define FIND(of, prefix, name) all = all && (*(void **)&of.name = dlsym(e, prefix #name)) != NULL
	FIND(espresso, "espresso_", create_context);
	FIND(espresso, "espresso_", context_destroy);
	FIND(espresso, "espresso_", create_plan);
	FIND(espresso, "espresso_", plan_destroy);
	FIND(espresso, "espresso_", plan_add_network);
	FIND(espresso, "espresso_", plan_build);
	FIND(espresso, "espresso_", plan_build_clean);
	FIND(espresso, "espresso_", plan_execute_sync);
	FIND(espresso, "espresso_", network_declare_output);
	FIND(espresso, "espresso_", network_bind_buffer);
	FIND(espresso, "espresso_", network_bind_cvpixelbuffer);
	FIND(espresso, "espresso_", network_change_input_blob_shapes_seq_rank);
	FIND(compiler, "e5rt_e5_compiler_", config_options_create);
	FIND(compiler, "e5rt_e5_compiler_", config_options_set_cache_bundle_location);
	FIND(compiler, "e5rt_e5_compiler_", config_options_release);
	FIND(compiler, "e5rt_e5_compiler_", create_with_config);
	FIND(compiler, "e5rt_e5_compiler_", release);
	FIND(compiler, "e5rt_e5_compiler_", options_create);
	FIND(compiler, "e5rt_e5_compiler_", options_set_compute_device_types_mask);
	FIND(compiler, "e5rt_e5_compiler_", options_release);
	FIND(compiler, "e5rt_e5_compiler_", compile);
#undef FIND
	return all && (*(void **)&library_release = dlsym(e, "e5rt_program_library_release")) != NULL;
}

/* The compiled network of this system, where the compiler puts it: under the system's build and a number for the network */
static NSString *
compiled(void)
{
	NSString *build = [[NSDictionary dictionaryWithContentsOfFile:@"/System/Library/CoreServices/SystemVersion.plist"]
	    objectForKey:@"ProductBuildVersion"];
	NSString *of = [NSString pathWithComponents:@[ KEPT, KEPT_BY_BUILD, build != nil ? build : @"" ]];

	for (NSString *one in [[NSFileManager defaultManager] enumeratorAtPath:of]) {
		if ([one hasSuffix:COMPILED]) {
			return [of stringByAppendingPathComponent:one];
		}
	}
	return nil;
}

static int
compile(void)
{
	void *config = NULL, *made = NULL, *options = NULL, *library = NULL;
	int wrong;

	[[NSFileManager defaultManager] createDirectoryAtPath:KEPT withIntermediateDirectories:YES attributes:nil error:NULL];
	if ((wrong = compiler.config_options_create(&config)) == 0 &&
	    (wrong = compiler.config_options_set_cache_bundle_location(config, KEPT.fileSystemRepresentation)) == 0 &&
	    (wrong = compiler.create_with_config(&made, config)) == 0 && (wrong = compiler.options_create(&options)) == 0 &&
	    (wrong = compiler.options_set_compute_device_types_mask(options, TYPES_CPU)) == 0) {
		wrong = compiler.compile(made, NETWORK.fileSystemRepresentation, options, &library);
	}
	if (library != NULL) {
		(void)library_release(&library);
	}
	if (options != NULL) {
		(void)compiler.options_release(&options);
	}
	if (made != NULL) {
		(void)compiler.release(&made);
	}
	if (config != NULL) {
		(void)compiler.config_options_release(&config);
	}
	return wrong;
}

static void
unload(void)
{
	if (loaded.network.plan != NULL) {
		espresso.plan_destroy(loaded.network.plan);
	}
	if (loaded.context != NULL) {
		espresso.context_destroy(loaded.context);
	}
	memset(&loaded, 0, sizeof(loaded));
}

/* The network at PATH, for pictures as large as PICTURE, and one look at that: the first has the GPU's programs made. 0, or what is wrong */
static int
load(NSString *path, CVPixelBufferRef picture)
{
	int wide = (int)CVPixelBufferGetWidth(picture), high = (int)CVPixelBufferGetHeight(picture), planes = 4, one = 1, rank = 3, wrong;
	const char *name = PICTURE_NAME;
	void *plan;

	loaded.context = espresso.create_context(ENGINE_METAL, -1);
	plan = loaded.context != NULL ? espresso.create_plan(loaded.context, 0) : NULL;
	if (plan == NULL) {
		return -1;
	}
	loaded.network.plan = plan;
	/* (its size can be changed once it has been built, and not while it is) */
	if ((wrong = espresso.plan_add_network(plan, path.fileSystemRepresentation, STORAGE_FLOAT16, &loaded.network)) != 0 ||
	    (wrong = espresso.network_declare_output(loaded.network, SKIN_NAME)) != 0 || (wrong = espresso.plan_build(plan)) != 0 ||
	    (wrong = espresso.plan_build_clean(plan)) != 0 ||
	    (wrong = espresso.network_change_input_blob_shapes_seq_rank(loaded.network, 1, &name, &wide, &high, &planes, &one, &one, &rank)) != 0 ||
	    (wrong = espresso.plan_build(plan)) != 0 ||
	    (wrong = espresso.network_bind_buffer(loaded.network, SKIN_NAME, &loaded.skin, BIND_OUTPUT, BIND_MEMORY, FORMAT_PLANES)) != 0 ||
	    (wrong = espresso.network_bind_cvpixelbuffer(loaded.network, name, NULL, picture)) != 0 ||
	    (wrong = espresso.plan_execute_sync(plan)) != 0) {
		return wrong;
	}
	if (loaded.skin.data == NULL || loaded.skin.storage != STORAGE_FLOAT32 || (int)loaded.skin.width != wide || (int)loaded.skin.height != high) {
		return -1;
	}
	loaded.wide = wide;
	loaded.high = high;
	return 0;
}

static void
make_ready(CVPixelBufferRef picture)
{
	const uint64_t from = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	int wrong = find_calls() ? 0 : -1;

	@autoreleasepool {
		NSString *path = wrong == 0 ? compiled() : nil;

		if (path != nil && load(path, picture) != 0) {
			/* (it was not written to its end, or is another system's: once more) */
			unload();
			[[NSFileManager defaultManager] removeItemAtPath:KEPT error:NULL];
			path = nil;
		}
		if (path == nil && wrong == 0) {
			hakios_camera_say("skin: its network is compiled, once");
			wrong = compile();
			path = compiled();
			if (path != nil) {
				hakios_camera_say("skin: compiled in %.0f s", ms_since(from) / 1000);
				wrong = load(path, picture);
			} else if (wrong == 0) {
				wrong = -1;
			}
		}
	}
	if (wrong == 0) {
		hakios_camera_say("skin: ready in %.1f s, for pictures of %d by %d", ms_since(from) / 1000, loaded.wide, loaded.high);
	} else {
		unload();
		hakios_camera_say("skin: not to be had (%d): the lights leave faces as they are", wrong);
	}
	atomic_store(&ready, wrong == 0 ? READY : NOT_TO_BE_HAD);
}

bool
hakios_skin_look(CVPixelBufferRef picture, uint8_t *to, size_t row)
{
	static unsigned looks;
	static double took;
	const uint64_t from = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	const int is = atomic_load(&ready);

	if (is == READY && ((int)CVPixelBufferGetWidth(picture) != loaded.wide || (int)CVPixelBufferGetHeight(picture) != loaded.high)) {
		/* (the phone has been turned) */
		hakios_skin_over();
		return false;
	}
	if (is != READY) {
		if (is == NOT_ASKED) {
			/* (a picture of its own: the one given is drawn into again while this takes its time) */
			CVPixelBufferRef any = NULL;

			(void)CVPixelBufferCreate(NULL, CVPixelBufferGetWidth(picture), CVPixelBufferGetHeight(picture),
			    CVPixelBufferGetPixelFormatType(picture), (CFDictionaryRef) @{ (id)kCVPixelBufferIOSurfacePropertiesKey : @{} }, &any);
			if (any == NULL) {
				return false;
			}
			atomic_store(&ready, MADE_READY);
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
				make_ready(any);
				CVPixelBufferRelease(any);
			});
		}
		return false;
	}
	const int wrong = espresso.network_bind_cvpixelbuffer(loaded.network, PICTURE_NAME, NULL, picture) != 0 ? -1 :
	    espresso.plan_execute_sync(loaded.network.plan);

	if (wrong != 0) {
		unload();
		hakios_camera_say("skin: a look failed (%d): the lights leave faces as they are", wrong);
		atomic_store(&ready, NOT_TO_BE_HAD);
		return false;
	}
	for (int y = 0; y < loaded.high; y++) {
		const float *line = (const float *)loaded.skin.data + y * loaded.skin.stride_height;

		for (int x = 0; x < loaded.wide; x++) {
			const float s = line[x * loaded.skin.stride_width];

			to[y * row + x] = (uint8_t)(s > 0 ? s < 1 ? s * 255 + 0.5f : 255 : 0);
		}
	}
	took += ms_since(from);
	if (++looks == 50) {
		hakios_camera_say("skin: 50 pictures looked at, %.0f ms each", took / looks);
		looks = 0;
		took = 0;
	}
	return true;
}

void
hakios_skin_over(void)
{
	int is = READY;

	/* (while it is made ready it is not ours: it stays then, for the next time) */
	if (atomic_compare_exchange_strong(&ready, &is, NOT_ASKED)) {
		unload();
	}
}
