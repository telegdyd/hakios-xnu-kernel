"""Exercise SSC diagnostic routing with synthetic protobuf messages on the host."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
ssc = (root / "drivers/board/ssc.c").read_text()


def section(start, end):
    return ssc[ssc.index(start):ssc.index(end, ssc.index(start))]


source = r"""
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "board/motion.h"
#define lck_mtx_lock(x) ((void)0)
#define lck_mtx_unlock(x) ((void)0)
#define tell(...) ((void)0)
#define mach_absolute_time() 42
#define strlcpy(d,s,n) snprintf(d,n,"%s",s)
#define gesture_event(...) assert(0)
#define proximity_event(...) assert(0)
#define config_event(...) assert(0)
static int samples;
#define sample_event(s,...) do { assert(s == HAKIOS_MOTION_LIGHT); samples++; } while(0)
""" + section("#define SSC_LOOKUP_ID", "static LCK_GRP_DECLARE") + \
    section("enum { PROBE_MAG", "static void say_raw") + \
    section("static uint32_t\nkeep_sample", "/* A line to the loader") + \
    section("static long long\nmilli", "#define MILLI") + \
    section("struct pr {", "/* ---- requests") + \
    section("static int\nsensor_of", "/* The stream as it runs") + \
    section("static void\nsay_raw", "/* A gesture") + \
    section("static uint32_t\nstep_bits", "/* A QMI frame") + r"""
#define ID 9,1,0,0,0,0,0,0,0,17,2,0,0,0,0,0,0,0
int main(void) {
    const uint8_t lookup[] = {10,13,'a','m','b','i','e','n','t','_','l','i','g','h','t',18,18,ID};
    const uint8_t sample[] = {10,18,ID,18,7,13,1,4,0,0,26,0};
    const uint8_t mode[] = {10,17,8,16,18,13,10,11,33,2,0,0,0,0,0,0,0,8,0};
    probe_enabled = 1;
    lookup_event(lookup,sizeof lookup);
    assert(sensor_of(1,2) == PROBE_LIGHT);
    attributes_event(PROBE_LIGHT, mode, sizeof mode);
    assert(!single_shot && !ssc.sensor[HAKIOS_MOTION_LIGHT].found);
    report(sample,sizeof sample);
    assert(!samples && ssc.sensor[PROBE_LIGHT].raw_said == 1);
    memset(&ssc,0,sizeof ssc);
    probe_enabled = 0;
    lookup_event(lookup,sizeof lookup);
    assert(sensor_of(1,2) == HAKIOS_MOTION_LIGHT);
    attributes_event(HAKIOS_MOTION_LIGHT, mode, sizeof mode);
    assert(single_shot == 1u << HAKIOS_MOTION_LIGHT);
    report(sample,sizeof sample);
    assert(samples == 1 && !ssc.sensor[PROBE_LIGHT].found);
    puts("PASS unfiltered light reports isolated, normal light routing intact");
    memset(&ssc,0,sizeof ssc);
    unsigned s = HAKIOS_MOTION_STEPS;
    ssc.sensor[s].found = true;
    ssc.sensor[s].low = 1;
    ssc.sensor[s].high = 2;
    uint8_t steps[] = {10,18,ID,18,9,13,4,4,0,0,26,2,8,15};
    report(steps,sizeof steps);
    assert(!ssc.motion.sample[s].count);
    strcpy(ssc.sensor[s].vendor,"oplus");
    report(steps,sizeof steps);
    steps[sizeof steps - 1] = 16;
    report(steps,sizeof steps);
    assert(ssc.motion.sample[s].count == 2 && ssc.ring.count[s] == 2);
    assert(milli(ssc.ring.sample[s][0].v[0]) == 15000);
    assert(milli(ssc.motion.sample[s].v[0]) == 16000);
    oplus_steps(123,(uint8_t[]){8,172,2},3);
    assert(ssc.motion.sample[s].hub_time == 123 && milli(ssc.motion.sample[s].v[0]) == 300000);
    oplus_steps(0,(uint8_t[]){8,128},2);
    oplus_steps(0,(uint8_t[]){8,255,255,255,255,16},6);
    oplus_steps(0,(uint8_t[]){16,0},2);
    assert(ssc.bad == 3 && ssc.ring.count[s] == 3);
    uint32_t cases[] = {0,1,50,127,128,1000000,16777215,16777217,16777219,0xffffffff};
    for (unsigned i=0;i<sizeof cases/sizeof *cases;i++) {
        float expected = cases[i];
        uint32_t bits;
        memcpy(&bits,&expected,4);
        assert(step_bits(cases[i]) == bits);
    }
    puts("PASS Oplus step totals, ring, vendor filtering and malformed events");
}
"""
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "probe-test"
    subprocess.run(["cc", "-std=gnu11", "-I", root / "include", "-x", "c", "-", "-o", exe],
                   input=source, text=True, check=True)
    subprocess.run([exe], check=True)
