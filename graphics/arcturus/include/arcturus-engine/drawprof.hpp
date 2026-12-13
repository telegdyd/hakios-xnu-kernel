#pragma once
// A draw's processor time by section (UI-PERF-PLAN.md task 19): which part of the C interface's draw, CommandBuffer::draw
// and render::encodeDraw the time goes to. Off until the plug-in turns it on (metal_fps); read and emptied by
// arcturus_engine_draw_profile.
#include <chrono>
#include <cstdint>
#if defined(__APPLE__)
#include <mach/mach_time.h>
#endif

namespace arcturus::engine::drawprof {

enum Section : uint32_t {
    kApiBindings,    // drawCommon: the two stages' tables, samplers, argument buffers
    kApiAfter,       // drawCommon: what the draw keeps alive after CommandBuffer::draw
    kNulls,          // CommandBuffer::draw: freshen, the null texture, private memory
    kProgramHit,     // the two programs' addresses, both already in this command buffer (CommandBuffer::programAddress)
    kProgramMiss,    // ... one or both not yet, so from the queue (CommandQueue::programBuffer, under its lock)
    kPiece,          // the draw's table piece, cut from the open slab
    kSlab,           // ... from a new slab (CommandQueue::takeSlab: a pooled one cleared, or one made)
    kJoin,           // whether the draw joins the open pass, GMEM's decision, closing the last pass
    kBegin,          // a new pass's head (encodeBegin) and its bookkeeping
    kCheck,          // encodeDraw up to the link: the checks, ranges, fetch, textures, UBOs, IBOs
    kTable,          // encodeDraw: the table's words
    kEmit,           // encodeDraw: the stream's words
    kDual,           // the same draw again for sysmem (a pass recorded both ways)
    kAppend,         // the body onto the pass's stream
    kUses,           // the buffers and textures the draw uses
    kCount
};

inline bool on = false;
inline uint64_t ticks[kCount] = {};
inline uint64_t draws = 0;
inline bool inDual = false;   // (encodeDraw's second recording of a draw, counted as kDual by its caller)

// Which way each draw's state went (DRAW-STATE-PLAN.md A1, A4), counted while ON: in draw-state groups in a sysmem
// pass, in a pass drawn in tiles, in a pass recorded both ways, or in the stream (groups off, or not for this pass);
// the words each way's draws added to their stream (the GMEM recording's, for a pass recorded both ways); and the
// pipelines' group sets made (render::StateGroups)
enum Way : uint32_t { kWayGroups, kWayGmem, kWayDual, kWayOff, kWays };
inline uint64_t ways[kWays] = {};
inline uint64_t wayWords[kWays] = {};
inline uint64_t groupSetsMade = 0;

// what the program and table-piece sections did, counted while ON (DRAW-STATE-PLAN.md A5 task 1): the program lookups
// that missed in their command buffer; of those, the ones the queue had and the ones it uploaded; the ticks spent
// waiting for the queue's lock there; the slabs taken, and of those the ones made rather than pooled; the ticks spent
// clearing pooled slabs. (dispatches' lookups and pieces count here too)
enum Count : uint32_t { kProgramMisses, kProgramResident, kProgramUploads, kProgramLockTicks, kSlabsTaken, kSlabsMade, kSlabClearTicks, kCounts };
inline uint64_t counts[kCounts] = {};
inline void count(Count c, uint64_t n = 1) {
    if (on) counts[c] += n;
}

inline uint64_t now() {
#if defined(__APPLE__)
    return mach_absolute_time();
#else
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
#endif
}

// a section from here to the next mark, or to the end of the scope
struct Clock {
    uint64_t last = on ? now() : 0;
    void mark(Section s) {
        if (last == 0) return;
        const uint64_t t = now();
        ticks[s] += t - last;
        last = t;
    }
};

}  // namespace arcturus::engine::drawprof
