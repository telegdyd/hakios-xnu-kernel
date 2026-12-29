// Low-resolution Z (LRZ): in a pass drawn in tiles, fragments that the pass's own later draws cover are dropped before
// their shader runs. The binning pass writes the depth of the draws that hide what is behind them into a small buffer (a
// 16-bit depth for each 8 x 8 samples), and the tiles' draws are tested against it first, whatever order they come in.
// On the phone eight screens' layers drawn back to front take 25 ms in place of 176, front to back the 22 they took: it is
// for games and 3D scenes. The system's own screens draw little or nothing under something else.
//
// The A730's alone, after turnip (Mesa 25.0.7, tu_lrz.cc): the fast clear (the buffer itself is never written to clear
// it), the direction tracked by the GPU too, one buffer a queue, cleared at each pass that uses it. Served: a pass in
// tiles whose depth is cleared, of draws in draw-state groups. Where turnip and gallium (fd6_emit.cc) differ, the
// stricter of the two; what a draw may do is lrzDraw's.
#ifndef ARCTURUS_ENGINE_LRZ_HPP
#define ARCTURUS_ENGINE_LRZ_HPP

#include "arcturus-engine/a6xx.hpp"
#include "arcturus-engine/gen7.hpp"
#include "arcturus-engine/render.hpp"

namespace arcturus::engine::render {

// fdl6_lrz_layout_init (freedreno_lrz_layout.h) for the attachment's level: PITCH in 16-bit depths, LAYER and TOTAL in
// bytes, the fast-clear bits and what the GPU keeps beside them (fd_lrzfc_layout<A7XX>) at LAYER
struct LrzLayout {
    uint32_t pitch = 0, layer = 0, total = 0;
};
constexpr uint32_t kLrzFastClearBytes = 1024, kLrzMetaBytes = 0x1800;

inline bool lrzLayout(uint32_t width, uint32_t height, uint32_t samples, LrzLayout* out) {
    if (samples == 4) width *= 2;
    if (samples >= 2) height *= 2;
    const uint32_t w = (width + 7) / 8, h = (height + 7) / 8;
    if (w == 0 || h == 0 || h > 1u << 14) return false;
    // (a bit for each 16 x 4 of its depths, in at most 1024 bytes)
    if (((w + 15) / 16 * ((h + 3) / 4) + 7) / 8 > kLrzFastClearBytes) return false;
    out->pitch = (w + 31) / 32 * 32;
    out->layer = out->pitch * ((h + 31) / 32 * 32) * 2;
    out->total = out->layer + kLrzMetaBytes;
    return true;
}

// a pass's buffer: where, how it is laid out, the depth it holds
struct Lrz {
    uint64_t address = 0;
    LrzLayout layout;
    uint32_t depthFormat = 0, depthView = 0;
};

// what the pass's draws have done to it so far
struct LrzState {
    bool valid = false;
    uint8_t direction = 0;   // LRZ_DIR_LE 1, LRZ_DIR_GE 2, once a draw has written depth
};

constexpr uint32_t kLrzDirLe = 1, kLrzDirGe = 2;

// GRAS_LRZ_CNTL for draw D of PROGRAM, 0 where it neither tests nor writes; S after it (tu6_calculate_lrz_state). The
// buffer must never hold a depth nearer than what hides the pixel in the end, so it is given up for the rest of the pass
// (VALID false) by a draw that writes depth in a way it cannot follow.
inline uint32_t lrzDraw(LrzState* s, const Program& program, const RenderPass& pass, const Draw& d) {
    if (!s->valid || pass.depth == nullptr) return 0;
    const uint32_t compare = d.depth.compare;
    const bool write = d.depth.write;
    if (compare == 7 && !write) return 0;   // (no depth test)
    auto giveUp = [&] {
        if (write) s->valid = false;
        return 0u;
    };
    const Stage& fs = program.fs;
    if (fs.depthRegid != a6xx::kRegidNone || fs.writesPos || fs.sampleMaskRegid != a6xx::kRegidNone || fs.writesSmask ||
        fs.stencilRefRegid != a6xx::kRegidNone || fs.writesStencilref) {
        return giveUp();   // (its depth, or whether it is there at all, only after the shader)
    }
    uint32_t direction = 0;
    switch (compare) {
    case 1: case 3: direction = kLrzDirLe; break;   // Less, LessEqual
    case 4: case 6: direction = kLrzDirGe; break;   // Greater, GreaterEqual
    case 5: case 7: return giveUp();                // NotEqual, Always: a depth of either direction
    default: return 0;                              // Never, Equal: the depth stays as it is
    }
    if (s->direction != 0 && s->direction != direction) return giveUp();
    // what is under it shows through, or stays where it does not write: it hides nothing behind it
    bool reads = fs.fbRead != 0 || fs.dualSrcBlend != 0;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Texture* t = i == 0 ? pass.color0 : pass.more[i - 1].texture;
        if (t == nullptr) continue;
        const ColorBlend& b = i == 0 ? program.blend : program.moreBlend[i - 1];
        reads |= b.enabled || (b.writeMask & 0xf) != 0xf || fs.colorRegid[i] == a6xx::kRegidNone;
    }
    if (reads && write) return giveUp();
    bool lrzWrite = write && !program.drops();
    if (d.stencil.enabled) {
        for (const StencilFace* f : {&d.stencil.front, &d.stencil.back}) {
            // (a stencil that is written wants every fragment, hidden or not; one kept whatever happens is not written)
            if (f->writeMask != 0 && (f->stencilFail | f->depthFail | f->pass) != 0) return giveUp();
            if (f->compare != 7) lrzWrite = false;
        }
    }
    if (write) s->direction = uint8_t(direction);
    return a6xx::A6XX_GRAS_LRZ_CNTL_ENABLE | (lrzWrite ? a6xx::A6XX_GRAS_LRZ_CNTL_LRZ_WRITE : 0u) |
           (direction == kLrzDirGe ? a6xx::A6XX_GRAS_LRZ_CNTL_GREATER : 0u) | (write ? a6xx::A6XX_GRAS_LRZ_CNTL_Z_TEST_ENABLE : 0u) |
           a6xx::A6XX_GRAS_LRZ_CNTL_DIR(direction) | a6xx::A6XX_GRAS_LRZ_CNTL_DIR_WRITE |
           a6xx::A6XX_GRAS_LRZ_CNTL_Z_FUNC(a6xx::adreno_compare_func(compare));
}

// GRAS_LRZ_CNTL2 beside it
constexpr uint32_t lrzCntl2(uint32_t cntl) {
    return cntl != 0 ? gen7::A7XX_GRAS_LRZ_CNTL2_DISABLE_ON_WRONG_DIR | gen7::A7XX_GRAS_LRZ_CNTL2_FC_ENABLE : 0u;
}

}  // namespace arcturus::engine::render

#endif
