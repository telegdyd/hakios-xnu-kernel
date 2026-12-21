"""Compile the driver's stream policy and inject's calibration with a fake clock and transport."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
ssc = (root / "drivers/board/ssc.c").read_text()
inject = (root / "userland/userland/src/inject.c").read_text()
source = r"""
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "board/motion.h"
#define lck_mtx_lock(x) ((void)0)
#define lck_mtx_unlock(x) ((void)0)
#define __unused
#define sleep_ms(x) ((void)0)
#define tell(...) ((void)0)
#define say(...) ((void)0)
#define ask_attributes(x) ((void)0)
#define ask_stream(s,rate) (++starts, transport_error)
#define ssc_request(...) (++stops, transport_error)
static uint64_t clock_ns;
static uint64_t now_ns(void) { return clock_ns; }
static int starts, stops, transport_error;
typedef struct { unsigned numer, denom; } mach_timebase_info_data_t;
static void mach_timebase_info(mach_timebase_info_data_t *b) { b->numer = b->denom = 1; }
""" + ssc[ssc.index("static const struct {"):ssc.index("static void say_raw")] + \
    ssc[ssc.index("static void\nssc_server"):ssc.index("/* ---- the thread")] + \
    ssc[ssc.index("struct stream_watch"):ssc.index("static void\nssc_thread")] + \
    inject[inject.index("#define MAG_CAL_MAX"):inject.index("static void\nmag_cal_dump")] + \
    "\n#define mag_cal_dump(...) ((void)0)\n" + \
    inject[inject.index("static bool\nmag_cal_solve"):inject.index("static float", inject.index("mag_cal_apply"))] + r"""
int main(void) {
    struct stream_watch w[7] = {0};
    ssc_server(NULL, true, 400, 1, 0, 9, 13);
    wanted = 1;
    ssc.sensor[0].found = true;
    transport_error = 5;
    follow_wanted(w);
    assert(!active && starts == 1);
    transport_error = 0;
    clock_ns += 5000000000ull;
    follow_wanted(w);
    assert(active == 1 && starts == 2);
    clock_ns += 3000000000ull;
    follow_wanted(w);
    assert(starts == 3 && ssc.retries == 1);
    ssc.motion.sample[0].count++;
    clock_ns += 5000000000ull;
    follow_wanted(w);
    assert(starts == 3);
    display_on = false;
    transport_error = 5;
    follow_wanted(w);
    follow_wanted(w);
    assert(active == 1 && stops == 1);
    clock_ns += 5000000000ull;
    transport_error = 0;
    follow_wanted(w);
    assert(!active && stops == 2);
    display_on = true;
    ssc.sensor[5].found = true;
    wanted |= 32;
    follow_wanted(w);
    assert(active == 33);
    display_on = false;
    follow_wanted(w);
    clock_ns += 60000000000ull;
    follow_wanted(w);
    assert(active == 32 && starts == 5);
    ssc_server(NULL, false, 400, 1, 0, 9, 13);
    assert(!active && !ssc.peer && !ssc.sensor[5].found);
    ssc_server(NULL, true, 400, 1, 0, 9, 14);
    assert(ssc.generation == 3 && ssc.peer == 14);
    for (int i = 0; i < 500; ++i) {
        double a = i * .12, b = 1.4 * sin(.037 * i);
        double x = -270 + 50*cos(a)*cos(b), y = 110 + 50*sin(a)*cos(b), z = 260 + 50*sin(b);
        clock_ns += 20000000;
        mag_cal_apply(&x,&y,&z,clock_ns);
    }
    assert(mag_cal.valid && fabs(mag_cal.radius - 50) < .01);
    int jumps = mag_cal.jumps;
    double x = -220, y = 110, z = 260;
    clock_ns += 5000000000ull;
    assert(mag_cal_apply(&x,&y,&z,clock_ns));
    assert(mag_cal.jumps == jumps && fabs(x - 50) < .01);
    x = NAN;
    assert(!mag_cal_apply(&x,&y,&z,clock_ns));
    puts("PASS stream retries, display, single peer replacement, calibration and pause");
}
"""
source = "#define QMI_SSC 400\n" + source
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "sensor-test"
    subprocess.run(["cc", "-std=gnu11", "-I", root / "include", "-x", "c", "-", "-lm", "-o", exe],
                   input=source, text=True, check=True)
    subprocess.run([exe], check=True)
