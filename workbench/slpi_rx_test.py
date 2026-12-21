"""Run the SLPI receive pump against mock SMEM and an exhausted allocator."""
from pathlib import Path
import tempfile
import subprocess

board = Path(__file__).resolve().parents[1] / "drivers/board"
slpi = (board / "slpi.c").read_text()
queue = (board / "glink_queue.h").read_text().replace("#include <mach/mach_types.h>", "")
source = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
static uint8_t smem[512];
static unsigned marks[16], bells;
#define smem_word(at) marks[at]
#define smem_poke(at, value) (marks[at] = (value))
#define hakios_barrier() ((void)0)
#define glink_ring() (++bells)
#define strlcpy(d,s,n) snprintf(d,n,"%s",s)
#define printable(...) ((void)0)
#define say(...) ((void)0)
#define Z_WAITOK 1
#define Z_NOWAIT 0
#define kalloc_data(n,flags) ((flags) ? malloc(n) : NULL)
""" + queue + slpi[slpi.index("#define MAX_INTENTS"):slpi.index("static void\nglink_ring")] + \
    slpi[slpi.index("static void\nglink_say"):slpi.index("static int\nglink_send")] + r"""
int main(void) {
    gl.up = true;
    gl.ours_size = gl.theirs_size = 256;
    gl.theirs = 256;
    struct slpi_chan *c = &gl.ch[CH_FASTRPC];
    c->theirs = 7;
    struct glink_message m = {GLINK_DATA, 7, 42}, ack;
    uint32_t data[] = {12,0,123,456,789};
    marks[GLINK_THEIR_TAIL] = 248;
    marks[GLINK_THEIR_HEAD] = 24;
    glink_queue_put(smem+256,256,248,&m,8,data,sizeof(data));
    marks[GLINK_OUR_HEAD] = 256 - GLINK_RESERVE;
    glink_pump_rx(true);
    assert(gl.ack_wait == 1 && !bells && !c->head && marks[GLINK_THEIR_TAIL] == 248);
    marks[GLINK_OUR_TAIL] = marks[GLINK_OUR_HEAD];
    glink_pump_rx(false);
    assert(gl.alloc_wait == 1 && !bells && !c->head && marks[GLINK_THEIR_TAIL] == 248);
    glink_pump_rx(true);
    glink_pump_rx(true);
    assert(gl.alloc_wait == 2 && bells == 1 && c->rx_pkts == 1 && marks[GLINK_THEIR_TAIL] == 24);
    assert(c->head == c->tail && c->head->len == 12 && !memcmp(c->head->data,data+2,12));
    glink_queue_peek(smem,256,marks[GLINK_OUR_TAIL],0,&ack,8);
    assert(ack.command == GLINK_DONE_REUSE && ack.param1 == c->ours && ack.param2 == 42);
    free(c->head);
    puts("PASS SLPI wrapped reply delivered once after TX and allocation stalls");
}
"""
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "pump"
    subprocess.run(["cc", "-std=c11", "-x", "c", "-", "-o", exe], input=source, text=True, check=True)
    subprocess.run([exe], check=True)
