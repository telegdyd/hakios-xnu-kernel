"""Verify negroni's generated light and proximity record and SLPI's SMEM writer."""
from pathlib import Path
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
board = root / "drivers/board"
slpi = (board / "slpi.c").read_text()
header = (board / "smem.h").read_text()
words = next(s for s in (board / "board.h").read_text().splitlines() if s.startswith("#define HAKIOS_OPLUS_SENSOR_WORDS"))
with tempfile.TemporaryDirectory() as tmp:
    subprocess.run([sys.executable, root / "tools/boards.py", "--devices", root.parent / "packages",
                    "gen", "--out", tmp], check=True)
    table = (Path(tmp) / "board_table.h").read_text()
    record = table.split(".oplus_alsps = ", 1)[1].split(" }", 1)[0] + " }"
    source = """
#include <stdint.h>
#include <stdio.h>
#include <stdbool.h>
#include <assert.h>
#include <string.h>
#include <stddef.h>
""" + words + "\n" + header[header.index("#define SMEM_GLOBAL"):header.rindex("#endif")] + """
#define __offsetof offsetof
#define lck_mtx_lock(x) ((void)0)
#define lck_mtx_unlock(x) ((void)0)
#define wr(...) ((void)0)
#define rd(...) 1
#define LOCK_US 1
#define sleep_ms(x) ((void)0)
#define ml_io_map(...) 1
#define hakios_barrier() ((void)0)
static unsigned smem_lock_base;
static uint8_t mem[8192];
static struct hakios_smem area = { mem, sizeof(mem) };
#define smem_peek(...) hakios_smem_peek(&area, __VA_ARGS__)
static void smem_poke(uint32_t off, uint32_t v) {
    assert(off <= sizeof(mem)-4 && off%4 == 0);
    memcpy(mem+off, &v, 4);
}
static const uint32_t *record = """ + record + ";\n" + slpi[slpi.index("static bool\nmake_item"):slpi.index("/* Android's Oplus")] + """
int main(void) {
    struct smem_partition h = { .size=8000, .free_uncached=32, .free_cached=5191 };
    struct smem_item item;
    memset(mem, 0xab, sizeof(mem));
    memcpy(mem+64, &h, sizeof(h));
    assert(!make_item(64,8000,130,record,5140));
    assert(mem[96] == 0xab);
    h.free_cached++;
    memcpy(mem+64, &h, sizeof(h));
    assert(make_item(64,8000,130,record,5140));
    assert(hakios_smem_items_of(&area,64,0,&item,1,130)==1 && item.size==5140);
    assert(memcmp(mem+item.offset,record,5140)==0);
    assert(mem[item.offset+5140]==0 && mem[item.offset+5144]==0xab);
    smem_poke(64+offsetof(struct smem_partition,free_cached),8000);
    assert(!make_item(64,8000,130,NULL,4));
    assert(make_item(64,8000,430,NULL,64));
    assert(HAKIOS_OPLUS_SENSOR_WORDS*4==5140);
    const uint32_t *als=record+280, *ps=record+373;
    assert(als[0]==3 && als[1]==0x0eff0202 && als[18]==1001 && als[37]==4 && als[43]==1057);
    assert(ps[0]==4 && ps[1]==als[1] && ps[2]==2 && ps[3]==187 && ps[4]==0);
    assert(ps[12]==300 && ps[30]==0xffffff01 && ps[34]==80 && ps[37]==1);
    puts("PASS SMEM 130 layout, bounds and padding");
}
"""
    exe = Path(tmp) / "smem"
    subprocess.run(["cc", "-std=c11", "-x", "c", "-", "-o", exe], input=source, text=True, check=True)
    subprocess.run([exe], check=True)
