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
#define strlcpy(d,s,n) snprintf(d,n,"%s",s)
#define gesture_event(...) assert(0)
#define proximity_event(...) assert(0)
#define config_event(...) assert(0)
static int samples;
#define sample_event(s,...) do { assert(s == HAKIOS_MOTION_LIGHT); samples++; } while(0)
""" + section("#define SSC_LOOKUP_ID", "static LCK_GRP_DECLARE") + \
    section("enum { PROBE_MAG", "static void say_raw") + \
    section("struct pr {", "/* ---- requests") + \
    section("static int\nsensor_of", "/* The stream as it runs") + \
    section("static void\nsay_raw", "/* A gesture") + \
    section("static void\nreport(", "/* A QMI frame") + r"""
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
}
"""
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "probe-test"
    subprocess.run(["cc", "-std=gnu11", "-I", root / "include", "-x", "c", "-", "-o", exe],
                   input=source, text=True, check=True)
    subprocess.run([exe], check=True)
