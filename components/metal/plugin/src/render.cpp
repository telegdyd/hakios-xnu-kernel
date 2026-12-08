// The render path (render.hpp): ONE draw of a Program into ONE colour target in SYSMEM mode, as compute.cpp encodes a
// dispatch -- the refusals first, by name, then the table, then the stream group by group under render::Options'
// switches. The register sequence is turnip's sysmem pass and r3d path with fd6 as the second witness (render.hpp's
// file comment names the functions); every value here cites the line it was read at. Nothing of this has run on the
// phone: the fake GPU (fake_gpu.cpp) holds the stream together, hakios-metal-probe stage 9 is what measures it.
//
// SPDX-License-Identifier: MIT
#include "hakios-metal/render.hpp"
#include "hakios-metal/drawprof.hpp"

#include <mutex>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <optional>
#include <tuple>
#include <type_traits>

#include "hakios-metal/a6xx.hpp"
#include "hakios-metal/gen7.hpp"
#include "hakios-metal/command.hpp"
#include "hakios-metal/texture.hpp"

namespace hakios::metal {

namespace render {

namespace {

using namespace a6xx;

std::string n(uint64_t v) { return std::to_string(v); }

// what the RB, SP_FS_MRT and the 2D engine's destination are given: the colour column of fd6_format_table.c, which
// differs from the TP's FMT for RGB10A2 (10_10_10_2_UNORM_DEST)
a6xx_format colorFmt(const FormatInfo& f) { return f.rbFmt != FMT6_NONE ? f.rbFmt : f.fmt6; }

bool refuse(std::string* why, const std::string& text) {
    if (why != nullptr) *why = text;
    return false;
}

const char* stageName(const Stage& s) {
    return s.k.name != nullptr ? s.k.name : s.kind == kStageVertex ? "the vertex stage" : s.kind == kStageTessEval ? "the post-tessellation stage" : "the fragment stage";
}

// a stage's name at the head of a refusal's sentence, its string made only when one is (a std::string of it at the top
// of vertexFetch and stageTextures was an allocation for each, every draw)
struct StageNameOf {
    const Stage& s;
};
std::string operator+(StageNameOf a, const char* b) { return std::string(stageName(a.s)) + b; }
std::string operator+(const std::string& a, StageNameOf b) { return a + stageName(b.s); }

// the A730 trace (render.hpp: setA730Trace): step N's number into word N, by the command processor as it gets there
uint64_t gA730Trace = 0;
void crumb(pm4::Stream& st, uint32_t step) {
    if (!st.gen7() || gA730Trace == 0) return;
    st.memWrite(gA730Trace + 4ull * step, &step, 1);
}

void reg(pm4::Stream& st, uint32_t r, uint32_t v) { gen7::registers(st, r, &v, 1); }

void reg64(pm4::Stream& st, uint32_t r, uint64_t a) {
    uint32_t v[2] = {uint32_t(a), uint32_t(a >> 32)};
    gen7::registers(st, r, v, 2);
}

// consecutive registers from R on, one type-4 (turnip's pkt4 of several)
void regs(pm4::Stream& st, uint32_t r, std::initializer_list<uint32_t> values) {
    uint32_t v[16];
    uint32_t count = 0;
    for (uint32_t x : values) v[count++] = x;
    gen7::registers(st, r, v, count);
}

// a type-7 packet of one word
void command1(pm4::Stream& st, uint32_t opcode, uint32_t word) { st.packet(opcode, &word, 1); }

void event(pm4::Stream& st, vgt_event_type e) {
    if (st.gen7()) { gen7::event(st, e); return; }
    uint32_t w = eventWrite0(e, false);
    st.packet(CP_EVENT_WRITE, &w, 1);
}

// the 4-word event: VALUE written to ADDRESS when it has completed. turnip's form (tu_emit_raw_event_write,
// tu_cmd_buffer.cc:48-70) has no TIMESTAMP bit; with it the GPU writes a timestamp instead and the wait below never
// ends (28 October, every compute dispatch). The bit is here for the fake GPU's test of that alone.
void eventTimestamp(pm4::Stream& st, vgt_event_type e, uint64_t address, uint32_t value, bool timestampBit) {
    if (st.gen7()) { gen7::event(st, e, address, value, true); return; }
    uint32_t w[4] = {eventWrite0(e, timestampBit), uint32_t(address), uint32_t(address >> 32), value};
    st.packet(CP_EVENT_WRITE, w, 4);
}

void waitForWord(pm4::Stream& st, uint64_t address, uint32_t value) {
    uint32_t w[6] = {waitRegMem0(WRITE_EQ, POLL_MEMORY), uint32_t(address), uint32_t(address >> 32), value, ~0u, kDelayLoopCycles};
    st.packet(CP_WAIT_REG_MEM, w, 6);
}

void waitForWordNot(pm4::Stream& st, uint64_t address, uint32_t value) {
    uint32_t w[6] = {waitRegMem0(WRITE_NE, POLL_MEMORY), uint32_t(address), uint32_t(address >> 32), value, ~0u, kDelayLoopCycles};
    st.packet(CP_WAIT_REG_MEM, w, 6);
}

void waitForWordAtLeast(pm4::Stream& st, uint64_t address, uint32_t value) {
    uint32_t w[4] = {0, uint32_t(address), uint32_t(address >> 32), value};
    st.packet(CP_WAIT_MEM_GTE, w, 4);
}

// CP_LOAD_STATE6_GEOM for the vertex stage's loads, _FRAG for the fragment stage's (tu6_stage2opcode, tu_shader.cc:1349;
// fd6_stage2opcode, fd6_emit.h:331-334): the program from GPU memory (ST6_SHADER, 128-byte units) or constants in
// the packet (ST6_CONSTANTS, vec4 units, the two address words zero as Mesa writes them)
uint32_t loadOpcode(const Stage& s) { return s.kind == kStageVertex ? uint32_t(CP_LOAD_STATE6_GEOM) : uint32_t(CP_LOAD_STATE6_FRAG); }
a6xx_state_block shaderBlock(const Stage& s) { return s.kind == kStageVertex ? SB6_VS_SHADER : SB6_FS_SHADER; }

void loadIndirect(pm4::Stream& st, const Stage& s, a6xx_state_type type, uint32_t dstOff, uint32_t units, uint64_t from) {
    uint32_t w[3] = {loadState6_0(dstOff, type, SS6_INDIRECT, shaderBlock(s), units), CP_LOAD_STATE6_1_EXT_SRC_ADDR(uint32_t(from)),
                     CP_LOAD_STATE6_2_EXT_SRC_ADDR_HI(uint32_t(from >> 32))};
    st.packet(loadOpcode(s), w, 3);
}

void loadDirect(pm4::Stream& st, const Stage& s, a6xx_state_type type, uint32_t dstOff, uint32_t units, const uint32_t* data, uint32_t dwords) {
    static thread_local std::vector<uint32_t> w;   // (kept: a new one was an allocation for every load, several a draw)
    w.clear();
    w.reserve(3 + dwords);
    w.push_back(loadState6_0(dstOff, type, SS6_DIRECT, shaderBlock(s), units));
    w.push_back(0);
    w.push_back(0);
    w.insert(w.end(), data, data + dwords);
    st.packet(loadOpcode(s), w.data(), uint32_t(w.size()));
}

// The colour target as RB_MRT[0], SP_FS_MRT_REG[0] and the sRGB registers name it, off the Texture's own fields: the
// format's .rb column is its .tex one for every served format (fd6_format_table.c's VTC rows: RGBA8 :163, BGRA8 :174,
// R32Uint :132, R32Float :136, RGBA16F :249, RGBA32F :284, so FormatInfo::fmt6 and swap are the colour ones too), the
// pitch is the layout's (texturePitch), the layer size the buffer's length (layerBytes2d, 4096-aligned, fdl6_view_init's
// layer_size at fd6_view.c:192), the base the buffer's address (64-aligned by the layout), BASE_GMEM 0 in sysmem
// (r3d_dst, tu_clear_blit.cc:1400). COLOR_UINT/SINT for the pure-integer formats (fd6_view.c:415-418). (texture.hpp
// declares no method for this; texture_test holds the same fields through the same encoders to the 64x64 literals.)
struct MrtWords {
    uint32_t bufInfo, pitch, arrayPitch, baseLo, baseHi, baseGmem, spFsMrtReg;
    bool srgb;
    uint32_t flagLo = 0, flagHi = 0, flagPitch = 0;   // a compressed target's flag buffer (RB_MRT_FLAG_BUFFER), 0 for a linear one
};

// the format RB_MRT_BUF_INFO names (GRAS_LRZ_MRT_BUF_INFO_0 repeats attachment 0's)
a6xx_format mrtFormatOf(uint32_t bufInfo) {
    return a6xx_format((bufInfo & A6XX_RB_MRT_BUF_INFO_COLOR_FORMAT__MASK) >> A6XX_RB_MRT_BUF_INFO_COLOR_FORMAT__SHIFT);
}

// (at mip level LEVEL: its address and its pitch -- fdl6_view_init's base_miplevel, the RB told the level alone)
MrtWords mrtWords(const Texture& t, uint32_t level, uint32_t slice = 0) {
    const FormatInfo& f = t.info();
    const TextureLevel L = t.level(level);
    MrtWords m{};
    // (a layer, a face or a depth plane: the slices are one 2D layout each, sliceBytes apart -- fd6_layout.c's layer_size)
    const uint64_t base = t.levelAddress(level) + (slice != 0 ? uint64_t(slice) * t.sliceBytes() : 0);
    // (a compressed one tiled, its components WZYX whatever the format's swap: "CCU ignores swap and always uses WZYX
    // when tiled", fd6_pipe2swap in fd6_format_table.c:370-375, which is what the sampled view reads it with)
    m.bufInfo = rbMrtBufInfo(colorFmt(f), t.compressed() ? TILE6_3 : TILE6_LINEAR, t.compressed() ? WZYX : f.swap);
    if (t.compressed()) {
        // its flag buffer, as tu6_emit_mrt / fd6 emit_mrt write it (fd6_view.c's FLAG_BUFFER_PITCH: the pitch, the layer
        // size over 4); RB_RENDER_CNTL.FLAG_MRTS turns its use on -- in a tile too, where turnip writes the same words
        // (tu6_emit_mrt and tu6_emit_render_cntl serve both modes)
        m.flagLo = uint32_t(t.flagAddress());
        m.flagHi = uint32_t(t.flagAddress() >> 32);
        m.flagPitch = A6XX_RB_MRT_FLAG_BUFFER_PITCH_PITCH(t.flagPitch()) | A6XX_RB_MRT_FLAG_BUFFER_PITCH_ARRAY_PITCH(t.flagLayerSize() >> 2);
    }
    m.pitch = rbMrtPitch(uint32_t(L.pitch));
    m.arrayPitch = rbMrtArrayPitch(uint32_t(t.buffer()->length()));
    m.baseLo = uint32_t(base);
    m.baseHi = uint32_t(base >> 32);
    m.baseGmem = 0;
    m.spFsMrtReg = spFsMrtReg(colorFmt(f), f.element == kElemInt, f.element == kElemUint);
    m.srgb = f.srgb;
    return m;
}

// The 3D pipeline's IBO table: ONE for every graphics stage (SP_IBO, loaded into SB6_IBO; turnip loads "one packet for
// all graphics stages", tu_pipeline.cc:180-185). It sits in the pass's kTableVsAt part (gfxIbos fills it).
constexpr uint32_t kGfxIboAt = kTableVsAt;
constexpr uint32_t kMaxGfxIbos = (kTableFsAt - kTableVsAt) / 64;
static_assert(kMaxGfxIbos >= kMaxVertexBuffers + kMaxTextureSlots, "the table holds an IBO per Metal buffer index and an image per texture index");
// a stage's IBO slots: its buffers and its images (ir3's num_ibos; a hand-built Stage may name its buffers alone)
uint32_t gfxIboCount(const Kernel& k) { return std::max(k.numSsbos, k.numIbos); }

// what both stages share with a compute Kernel, refused as compute.cpp refuses it, plus what the first draw does not
// serve in either stage (render.hpp's list)
bool checkStage(const Stage& s, std::string* why) {
    const Kernel& k = s.k;
    auto name = [&s]() { return std::string(stageName(s)); };   // (built only for a refusal: a string a draw is an allocation a draw)
    if (k.instrlen == 0 || uint64_t(k.numWords) * 4 < uint64_t(k.instrlen) * 128) {
        return refuse(why, name() + ": " + n(k.numWords) + " words do not hold its instrlen of " + n(k.instrlen) + " units");
    }
    if (k.numSamp > 31) {
        return refuse(why, name() + ": numSamp " + n(k.numSamp) + " does not fit SP_xS_CONFIG.NSAMP's 5 bits (31 at most)");
    }
    // A `constant` buffer is a range ir3 pushes or an ldc through a UBO descriptor (uboDescriptors); a `device` one an
    // SSBO through the 3D pipeline's IBO table (gfxIbos), its slots the Metal buffer indices; an image (a [[texture(i)]]
    // written or read_write) the same table's slot numSsbos + i (ir3_image.c:50-52)
    if (gfxIboCount(k) > kMaxGfxIbos) {
        return refuse(why, name() + " has " + n(gfxIboCount(k)) + " IBO slots for " + n(k.numSsbos) + " device buffer(s): the 3D IBO table holds " + n(kMaxGfxIbos));
    }
    if (k.numUbos > kMaxVertexBuffers) {
        return refuse(why, name() + " indexes " + n(k.numUbos) + " constant buffers: Metal's buffer table has " + n(kMaxVertexBuffers));
    }
    if (k.numTextureSlots > kMaxDrawTextureSlots || (k.samplerMask >> kMaxDrawTextureSlots) != 0) {
        return refuse(why, name() + " names texture or sampler indices past " + n(kMaxDrawTextureSlots - 1) + ": the tables hold " + n(kMaxDrawTextureSlots));
    }
    for (uint32_t i = k.numTextureSlots; i < kMaxTextureSlots; i++) {
        if (k.textures[i].kind == kTexSampled) {
            return refuse(why, name() + " samples texture " + n(i) + " past its numTextureSlots of " + n(k.numTextureSlots) + ": the stage's tables disagree");
        }
    }
    if (k.driverParamsOffsetVec4 >= 0 && s.kind != kStageVertex) {
        // an FS's driver params (subgroup size, the fragment density words) are not worked out here
        return refuse(why, name() + " reads driver params at vec4 " + n(uint32_t(k.driverParamsOffsetVec4)) + ": only a vertex stage's are served");
    }
    if (k.driverParamsOffsetVec4 >= 0 && uint32_t(k.driverParamsOffsetVec4) + 1 > k.constlen) {
        return refuse(why, name() + ": its driver params at vec4 " + n(uint32_t(k.driverParamsOffsetVec4)) + " run past its constlen of " + n(k.constlen));
    }
    if (k.constantDataSize != 0 && (k.constantDataUbo == 0 || uint64_t(k.constantDataOffset) + k.constantDataSize > 4ull * k.numWords)) {
        return refuse(why, name() + " carries " + n(k.constantDataSize) + " bytes of constant data that no UBO of ir3's reads, or outside its words");
    }
    uint32_t immUnits = (k.numImmediates + 3) / 4;
    if (immUnits != 0 && k.immediatesOffsetVec4 + immUnits > k.constlen) {
        return refuse(why, name() + ": " + n(immUnits) + " vec4 of constants at " + n(k.immediatesOffsetVec4) + " run past its constlen of " + n(k.constlen));
    }
    return true;
}

// A pushed constant range of a stage as the GPU reads it: DST_OFF, units and the address in the bound buffer -- or, when
// that address is not a multiple of 16, the words themselves. CP_LOAD_STATE6 reads an indirect source from the address
// rounded down to 16 bytes (probe 9o4: bound at 4, 8 or 120 the consts held the 4, 8 or 8 bytes before the colour;
// at 16 the colour), while Metal binds a constant buffer at any multiple of 4 and CoreAnimation binds its uniforms at
// multiples of 8. Such a range is loaded direct from the bytes as they are when the draw is encoded: a snapshot, which
// is what -setFragmentBytes: gives anyway, and what a caller that writes its uniforms before encoding cannot tell apart.
struct PushedRange {
    uint32_t offsetVec4 = 0, units = 0;
    uint64_t from = 0;
    uint32_t wordsOff = 0, wordsCount = 0;   // wordsCount != 0: load from wordPool instead of reading FROM
    // FROM not a multiple of 16: copied by the command processor to the draw's table at COPY_AT first and loaded from
    // there (placeCopies), or, past the table's room, read by this processor into wordPool. The buffers are write-combined
    // for this processor, and its reads of them go to memory one by one: CoreAnimation binds its uniforms at multiples
    // of 8, and copying them so took 50-160 us a draw on the phone, most of a draw's encoding
    bool copy = false;
    uint32_t copyAt = 0;
    const Buffer* buffer = nullptr;
    uint64_t bufferOffset = 0;
};

// The stage's pushed ranges against its own [[buffer(n)]] table, by compute's rules (compute.cpp: the range is ir3's,
// in whole vec4 and padded -- a 16-byte float4 is pushed as 64 bytes -- so the read must stay inside the bound object's
// pages, not inside the length bound; it must land inside the stage's constlen). False with *why naming the stage.
bool pushedRanges(const Stage& s, const Bindings& b, std::vector<PushedRange>* out, std::vector<uint32_t>* wordPool, std::string* why) {
    const Kernel& k = s.k;
    auto name = [&s]() { return std::string(stageName(s)); };   // (built only for a refusal: a string a draw is an allocation a draw)
    for (uint32_t i = 0; i < k.numUboRanges; i++) {
        const KernelUboRange& r = k.uboRanges[i];
        // the constant data's range (a module's constant table, kernel.hpp: constantDataUbo): its words direct, from
        // the program's own, past their end zeros (ir3 pushes whole vec4, the table need not fill the last)
        if (k.constantDataUbo != 0 && r.block == k.constantDataUbo - 1) {
            if (r.offsetVec4 + r.sizeDwords / 4 > k.constlen) {
                return refuse(why, name() + ": its constant data's range at vec4 " + n(r.offsetVec4) + " runs past its constlen of " + n(k.constlen));
            }
            const uint32_t off = uint32_t(wordPool->size());
            wordPool->resize(off + r.sizeDwords, 0u);
            uint32_t* dst = wordPool->data() + off;
            for (uint32_t d = 0; d < r.sizeDwords; d++) {
                const uint64_t at = uint64_t(r.startDword + d) * 4;
                if (at + 4 <= k.constantDataSize) dst[d] = k.words[k.constantDataOffset / 4 + r.startDword + d];
            }
            PushedRange p;
            p.offsetVec4 = r.offsetVec4;
            p.units = r.sizeDwords / 4;
            p.wordsOff = off;
            p.wordsCount = r.sizeDwords;
            out->push_back(p);
            continue;
        }
        if (r.block >= b.buffers.size() || b.buffers[r.block].buffer == nullptr) {
            return refuse(why, name() + ": no buffer bound at index " + n(r.block) + " (its constant buffer)");
        }
        const Binding& x = b.buffers[r.block];
        if (x.offset % 4 != 0 || x.offset > x.buffer->length()) {
            return refuse(why, name() + ": buffer " + n(r.block) + ": offset " + n(x.offset) + " is not a multiple of 4 inside it");
        }
        uint64_t bytes = x.buffer->length() - x.offset, mapped = x.buffer->bo().size() - x.offset;
        if (r.sizeDwords == 0 || r.sizeDwords % 4 != 0) {
            return refuse(why, name() + ": a constant range of " + n(r.sizeDwords) + " dwords, not a whole number of vec4");
        }
        if (r.offsetVec4 + r.sizeDwords / 4 > k.constlen) {
            return refuse(why, name() + ": constant buffer " + n(r.block) + "'s range at vec4 " + n(r.offsetVec4) + " runs past its constlen of " + n(k.constlen));
        }
        // ir3's range is padded to whole vec4 and past them: tri_cflat reads 16 bytes and the range is 64. Where it runs off the
        // object's pages the command processor would read past them, so this processor loads it instead: the bound bytes the
        // range covers -- all a stage may read, by Metal's rules -- and zeros for the padding. iOS 27's window server binds
        // 48 bytes at the last 48 of a page for a draw whose range is 64 (A2Xghfc), every time the lock screen is swiped.
        if (uint64_t(r.startDword) * 4 + uint64_t(r.sizeDwords) * 4 > mapped) {
            if (x.buffer->contents() == nullptr) {
                return refuse(why, name() + " reads " + n(r.sizeDwords * 4) + " bytes at " + n(r.startDword * 4) + " of constant buffer " + n(r.block) + "; " +
                                       n(bytes) + " are bound and " + n(mapped) + " mapped behind the offset, and nothing maps them here to load from");
            }
            const uint32_t off = uint32_t(wordPool->size());
            wordPool->resize(off + r.sizeDwords, 0u);
            uint32_t* dst = wordPool->data() + off;
            const uint8_t* at = static_cast<const uint8_t*>(x.buffer->contents()) + x.offset;
            for (uint32_t d = 0; d < r.sizeDwords; d++) {
                const uint64_t byte = uint64_t(r.startDword + d) * 4;
                if (byte + 4 <= bytes) memcpy(&dst[d], at + byte, 4);
            }
            PushedRange p;
            p.offsetVec4 = r.offsetVec4;
            p.units = r.sizeDwords / 4;
            p.wordsOff = off;
            p.wordsCount = r.sizeDwords;
            out->push_back(p);
            continue;
        }
        PushedRange p;
        p.offsetVec4 = r.offsetVec4;
        p.units = r.sizeDwords / 4;
        p.from = x.buffer->gpuAddress() + x.offset + 4ull * r.startDword;
        if (p.from % 16 != 0) {
            p.copy = true;
            p.buffer = x.buffer;
            p.bufferOffset = x.offset + 4ull * r.startDword;
        }
        out->push_back(p);
    }
    return true;
}

// gl_vert_attrib's VERT_ATTRIB_GENERIC0 (Mesa shader_enums.h): a VS input at this slot + n is [[attribute(n)]]
constexpr uint32_t kVertAttribGeneric0 = 15;

// The served MTLVertexFormats as the fetch reads them: fd6_format_table.c's vertex column (VTC/VT_ rows), the bytes one
// element takes, and whether the decoded value is a float (VFD_DECODE_INSTR.FLOAT: set unless the format is a pure
// integer one, tu_pipeline.cc:2356)
struct VertexFormatInfo {
    VertexFormat format;
    a6xx_format fmt6;
    a3xx_color_swap swap;
    uint32_t bytes;
    bool isFloat;
    const char* name;
};
const VertexFormatInfo kVertexFormats[] = {
    {VertexFormat::kUChar2, FMT6_8_8_UINT, WZYX, 2, false, "UChar2"},   // fd6_format_table.c:97
    {VertexFormat::kUChar3, FMT6_8_8_8_UINT, WZYX, 3, false, "UChar3"},   // fd6_format_table.c:124
    {VertexFormat::kUChar4, FMT6_8_8_8_8_UINT, WZYX, 4, false, "UChar4"},   // fd6_format_table.c:169
    {VertexFormat::kChar2, FMT6_8_8_SINT, WZYX, 2, false, "Char2"},   // fd6_format_table.c:98
    {VertexFormat::kChar3, FMT6_8_8_8_SINT, WZYX, 3, false, "Char3"},   // fd6_format_table.c:125
    {VertexFormat::kChar4, FMT6_8_8_8_8_SINT, WZYX, 4, false, "Char4"},   // fd6_format_table.c:170
    {VertexFormat::kUChar2Normalized, FMT6_8_8_UNORM, WZYX, 2, true, "UChar2Normalized"},   // fd6_format_table.c:95
    {VertexFormat::kUChar3Normalized, FMT6_8_8_8_UNORM, WZYX, 3, true, "UChar3Normalized"},   // fd6_format_table.c:122
    {VertexFormat::kUChar4Normalized, FMT6_8_8_8_8_UNORM, WZYX, 4, true, "UChar4Normalized"},   // fd6_format_table.c:163
    {VertexFormat::kChar2Normalized, FMT6_8_8_SNORM, WZYX, 2, true, "Char2Normalized"},   // fd6_format_table.c:96
    {VertexFormat::kChar3Normalized, FMT6_8_8_8_SNORM, WZYX, 3, true, "Char3Normalized"},   // fd6_format_table.c:123
    {VertexFormat::kChar4Normalized, FMT6_8_8_8_8_SNORM, WZYX, 4, true, "Char4Normalized"},   // fd6_format_table.c:167
    {VertexFormat::kUShort2, FMT6_16_16_UINT, WZYX, 4, false, "UShort2"},   // fd6_format_table.c:151
    {VertexFormat::kUShort3, FMT6_16_16_16_UINT, WZYX, 6, false, "UShort3"},   // fd6_format_table.c:232
    {VertexFormat::kUShort4, FMT6_16_16_16_16_UINT, WZYX, 8, false, "UShort4"},   // fd6_format_table.c:243
    {VertexFormat::kShort2, FMT6_16_16_SINT, WZYX, 4, false, "Short2"},   // fd6_format_table.c:152
    {VertexFormat::kShort3, FMT6_16_16_16_SINT, WZYX, 6, false, "Short3"},   // fd6_format_table.c:233
    {VertexFormat::kShort4, FMT6_16_16_16_16_SINT, WZYX, 8, false, "Short4"},   // fd6_format_table.c:245
    {VertexFormat::kUShort2Normalized, FMT6_16_16_UNORM, WZYX, 4, true, "UShort2Normalized"},   // fd6_format_table.c:149
    {VertexFormat::kUShort3Normalized, FMT6_16_16_16_UNORM, WZYX, 6, true, "UShort3Normalized"},   // fd6_format_table.c:230
    {VertexFormat::kUShort4Normalized, FMT6_16_16_16_16_UNORM, WZYX, 8, true, "UShort4Normalized"},   // fd6_format_table.c:239
    {VertexFormat::kShort2Normalized, FMT6_16_16_SNORM, WZYX, 4, true, "Short2Normalized"},   // fd6_format_table.c:150
    {VertexFormat::kShort3Normalized, FMT6_16_16_16_SNORM, WZYX, 6, true, "Short3Normalized"},   // fd6_format_table.c:231
    {VertexFormat::kShort4Normalized, FMT6_16_16_16_16_SNORM, WZYX, 8, true, "Short4Normalized"},   // fd6_format_table.c:241
    {VertexFormat::kHalf2, FMT6_16_16_FLOAT, WZYX, 4, true, "Half2"},   // fd6_format_table.c:155
    {VertexFormat::kHalf3, FMT6_16_16_16_FLOAT, WZYX, 6, true, "Half3"},   // fd6_format_table.c:236
    {VertexFormat::kHalf4, FMT6_16_16_16_16_FLOAT, WZYX, 8, true, "Half4"},   // fd6_format_table.c:249
    {VertexFormat::kFloat, FMT6_32_FLOAT, WZYX, 4, true, "Float"},   // fd6_format_table.c:136
    {VertexFormat::kFloat2, FMT6_32_32_FLOAT, WZYX, 8, true, "Float2"},   // fd6_format_table.c:258
    {VertexFormat::kFloat3, FMT6_32_32_32_FLOAT, WZYX, 12, true, "Float3"},   // fd6_format_table.c:272
    {VertexFormat::kFloat4, FMT6_32_32_32_32_FLOAT, WZYX, 16, true, "Float4"},   // fd6_format_table.c:284
    {VertexFormat::kInt, FMT6_32_SINT, WZYX, 4, false, "Int"},   // fd6_format_table.c:133
    {VertexFormat::kInt2, FMT6_32_32_SINT, WZYX, 8, false, "Int2"},   // fd6_format_table.c:255
    {VertexFormat::kInt3, FMT6_32_32_32_SINT, WZYX, 12, false, "Int3"},   // fd6_format_table.c:269
    {VertexFormat::kInt4, FMT6_32_32_32_32_SINT, WZYX, 16, false, "Int4"},   // fd6_format_table.c:280
    {VertexFormat::kUInt, FMT6_32_UINT, WZYX, 4, false, "UInt"},   // fd6_format_table.c:132
    {VertexFormat::kUInt2, FMT6_32_32_UINT, WZYX, 8, false, "UInt2"},   // fd6_format_table.c:254
    {VertexFormat::kUInt3, FMT6_32_32_32_UINT, WZYX, 12, false, "UInt3"},   // fd6_format_table.c:268
    {VertexFormat::kUInt4, FMT6_32_32_32_32_UINT, WZYX, 16, false, "UInt4"},   // fd6_format_table.c:278
    {VertexFormat::kUChar4Normalized_BGRA, FMT6_8_8_8_8_UNORM, WXYZ, 4, true, "UChar4Normalized_BGRA"},   // fd6_format_table.c:174
    {VertexFormat::kUChar, FMT6_8_UINT, WZYX, 1, false, "UChar"},   // fd6_format_table.c:46
    {VertexFormat::kChar, FMT6_8_SINT, WZYX, 1, false, "Char"},   // fd6_format_table.c:47
    {VertexFormat::kUCharNormalized, FMT6_8_UNORM, WZYX, 1, true, "UCharNormalized"},   // fd6_format_table.c:44
    {VertexFormat::kCharNormalized, FMT6_8_SNORM, WZYX, 1, true, "CharNormalized"},   // fd6_format_table.c:45
    {VertexFormat::kUShort, FMT6_16_UINT, WZYX, 2, false, "UShort"},   // fd6_format_table.c:72
    {VertexFormat::kShort, FMT6_16_SINT, WZYX, 2, false, "Short"},   // fd6_format_table.c:73
    {VertexFormat::kUShortNormalized, FMT6_16_UNORM, WZYX, 2, true, "UShortNormalized"},   // fd6_format_table.c:70
    {VertexFormat::kShortNormalized, FMT6_16_SNORM, WZYX, 2, true, "ShortNormalized"},   // fd6_format_table.c:71
    {VertexFormat::kHalf, FMT6_16_FLOAT, WZYX, 2, true, "Half"},   // fd6_format_table.c:76
};
const VertexFormatInfo* vertexFormatInfo(VertexFormat f) {
    static const struct Lookup {
        const VertexFormatInfo* byId[54] = {};
        Lookup() {
            for (const VertexFormatInfo& i : kVertexFormats) {
                const uint32_t idx = static_cast<uint32_t>(i.format);
                if (idx < 54) byId[idx] = &i;
            }
        }
    } kLookup;
    const uint32_t id = static_cast<uint32_t>(f);
    return id < 54 ? kLookup.byId[id] : nullptr;
}

// What the vertex fetch registers get: decode entry n per [[attribute(n)]] up to the highest one the VS reads (holes
// zero, as turnip writes them), fetch entry b per Metal buffer index used.
struct VertexFetch {
    uint32_t count = 0;            // VFD_CONTROL_0.FETCH_CNT = DECODE_CNT (turnip writes both as the attribute count)
    uint32_t decode[kMaxVertexAttributes];
    uint32_t stepRate[kMaxVertexAttributes];
    uint32_t dest[kMaxVertexAttributes];
    bool used[kMaxVertexBuffers];
    uint64_t base[kMaxVertexBuffers];
    uint32_t size[kMaxVertexBuffers];
    uint32_t stride[kMaxVertexBuffers];
};

// The VS's attributes against the descriptor and the VS's own [[buffer(n)]] table. Refused by name: an attribute the
// descriptor does not describe, a format not served, an offset or stride past the 12-bit fields (a6xx.xml:4620-4634),
// a step other than per vertex, a stride of 0, no buffer bound at the layout's index, and a fetch that reads past the
// bound length for the draw's last vertex (Metal requires the bytes to be there; the GPU would read whatever follows).
bool vertexFetch(const Stage& vs, const VertexDescriptor& vd, const Draw& draw, const Bindings& b, VertexFetch* f, std::string* why) {
    std::memset(static_cast<void*>(f), 0, sizeof *f);
    auto name = [&]() { return std::string(stageName(vs)); };   // (built only for a refusal, DRAW-STATE-PLAN.md A2)
    for (uint32_t i = 0; i < vs.numInputs; i++) {
        const StageInput& in = vs.inputs[i];
        if (in.sysval || in.regid == kRegidNone) continue;
        if (in.slot < kVertAttribGeneric0 || in.slot - kVertAttribGeneric0 >= kMaxVertexAttributes) {
            return refuse(why, name() + ": an input at slot " + n(in.slot) + " that is not a [[stage_in]] attribute");
        }
        const uint32_t loc = in.slot - kVertAttribGeneric0;
        const VertexAttribute& a = vd.attributes[loc];
        if (a.format == VertexFormat::kInvalid) {
            return refuse(why, name() + " reads [[attribute(" + n(loc) + ")]], which the vertex descriptor does not describe");
        }
        const VertexFormatInfo* fi = vertexFormatInfo(a.format);
        if (fi == nullptr) {
            return refuse(why, name() + ": [[attribute(" + n(loc) + ")]] is MTLVertexFormat " + n(uint32_t(a.format)) +
                                   ": the 1010102, RG11B10 and RGB9E5 formats are not served");
        }
        if (a.bufferIndex >= kMaxVertexBuffers) {
            return refuse(why, name() + ": [[attribute(" + n(loc) + ")]] is fetched from buffer " + n(a.bufferIndex) + ": the layouts are 0 to 30");
        }
        if (a.offset > 0xfff) {
            return refuse(why, name() + ": [[attribute(" + n(loc) + ")]] at offset " + n(a.offset) + ": VFD_DECODE_INSTR.OFFSET holds 12 bits");
        }
        const VertexLayout& l = vd.layouts[a.bufferIndex];
        const bool perInstance = l.step == VertexStep::kPerInstance;
        if (l.step != VertexStep::kPerVertex && !perInstance) {
            return refuse(why, name() + ": buffer " + n(a.bufferIndex) + " steps " + (l.step == VertexStep::kConstant ? "constantly" : "in an unknown way") +
                                   ": per-vertex and per-instance fetch are served");
        }
        if (perInstance && l.stepRate == 0) {
            return refuse(why, name() + ": buffer " + n(a.bufferIndex) + " steps per instance at a rate of 0: Metal's step rate is 1 or more");
        }
        if (l.stride == 0 || l.stride > 0xfff) {
            return refuse(why, name() + ": buffer " + n(a.bufferIndex) + "'s stride of " + n(l.stride) + ": 1 to 4095 bytes (VFD_FETCH_STRIDE holds 12 bits)");
        }
        if (a.bufferIndex >= b.buffers.size() || b.buffers[a.bufferIndex].buffer == nullptr) {
            return refuse(why, name() + ": no buffer bound at index " + n(a.bufferIndex) + " (the vertex buffer of [[attribute(" + n(loc) + ")]])");
        }
        const Binding& x = b.buffers[a.bufferIndex];
        if (x.offset > x.buffer->length()) {
            return refuse(why, name() + ": buffer " + n(a.bufferIndex) + ": offset " + n(x.offset) + " lies past its end");
        }
        const uint64_t bytes = x.buffer->length() - x.offset;
        // the last element the draw fetches: for a per-instance attribute baseInstance + (instanceCount - 1) / stepRate
        // (VFD_INSTANCE_START_OFFSET is added after the divisor, as Vulkan's firstInstance is); for a per-vertex
        // one the last vertex, which an indexed draw names only in its index buffer -- there the check is the GPU's own
        // (VFD_FETCH_SIZE bounds the fetch: an index past it reads zeros, robust-buffer style, not what follows)
        // (an indirect draw's counts are the GPU's to read: every attribute is bounded by the fetch size alone, as above)
        if ((!perInstance && draw.indexBuffer != nullptr) || draw.indirect != nullptr) {
            f->decode[loc] = vfdDecodeInstr(a.bufferIndex, a.offset, perInstance, fi->fmt6, fi->swap, fi->isFloat);
            f->stepRate[loc] = perInstance ? l.stepRate : 0;
        } else {
            const uint64_t last = perInstance ? uint64_t(draw.baseInstance) + uint64_t(draw.instanceCount == 0 ? 0 : draw.instanceCount - 1) / l.stepRate
                                              : uint64_t(draw.vertexStart) + (draw.vertexCount == 0 ? 0 : draw.vertexCount - 1);
            const uint64_t need = last * l.stride + a.offset + fi->bytes;
            if (need > bytes) {
                return refuse(why, name() + ": [[attribute(" + n(loc) + ")]] of " + (perInstance ? "instance step " : "vertex ") + n(uint32_t(last)) + " ends at byte " +
                                       n(need) + " of buffer " + n(a.bufferIndex) + "; " + n(bytes) + " are bound");
            }
            // per instance: INSTANCED and the divisor in VFD_DECODE_STEP_RATE (tu6_emit_vertex_input, tu_pipeline.cc:2345-2354);
            // per vertex: turnip's divisor 0, unread when not INSTANCED (fd6 writes 1, fd6_context.cc:97-98)
            f->decode[loc] = vfdDecodeInstr(a.bufferIndex, a.offset, perInstance, fi->fmt6, fi->swap, fi->isFloat);
            f->stepRate[loc] = perInstance ? l.stepRate : 0;
        }
        f->dest[loc] = vfdDestCntlInstr(in.compmask, in.regid);
        f->count = std::max(f->count, loc + 1);
        f->used[a.bufferIndex] = true;
        f->base[a.bufferIndex] = x.buffer->gpuAddress() + x.offset;
        f->size[a.bufferIndex] = uint32_t(std::min<uint64_t>(bytes, 0xffffffffu));
        f->stride[a.bufferIndex] = l.stride;
    }
    // the unused decode entries below the count: VFD_DEST_CNTL_INSTR writes no register (turnip :1606-1610)
    for (uint32_t loc = 0; loc < f->count; loc++) {
        if (f->decode[loc] == 0) f->dest[loc] = vfdDestCntlInstr(0, kRegidNone);
    }
    return true;
}

bool finite(double v) { return std::isfinite(v); }

// float to IEEE half, rounding to nearest even as _mesa_float_to_half does (r2d_clear_value's R2D_FLOAT16 branch)
uint32_t halfOf(float f) {
    uint32_t x;
    memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u;
    const uint32_t absx = x & 0x7fffffffu;
    if (absx > 0x7f800000u) return sign | 0x7e00u;            // NaN: a quiet one
    if (absx >= 0x477ff000u) return sign | 0x7c00u;           // rounds to or past 65520: infinity
    if (absx < 0x38800000u) {                                 // below the smallest normal half: a subnormal or 0
        float a;
        memcpy(&a, &absx, 4);
        return sign | uint32_t(std::nearbyint(double(a) * 16777216.0));   // in units of 2^-24, round-half-even
    }
    const uint32_t mant = absx & 0x007fffffu;
    uint32_t h = ((absx >> 23) - 112u) << 10 | (mant >> 13);
    const uint32_t rest = mant & 0x1fffu;
    if (rest > 0x1000u || (rest == 0x1000u && (h & 1u))) h++;
    return sign | h;
}

// util_format_linear_to_srgb_float (u_format_srgb.h), in float as Mesa computes it
float linearToSrgb(float c) {
    if (!(c > 0.0f)) return 0.0f;
    if (c < 0.0031308f) return 12.92f * c;
    if (c < 1.0f) return 1.055f * std::pow(c, 0.41666f) - 0.055f;
    return 1.0f;
}

// tu_pack_float32_for_unorm(v, 8): _mesa_lroundevenf(CLAMP(v, 0, 1) * 255)
uint32_t unorm8Of(float v) {
    float c = v > 0.0f ? (v < 1.0f ? v : 1.0f) : 0.0f;
    return uint32_t(std::nearbyint(c * 255.0f));
}

// What a Clear writes: the 2D engine's intermediate format and RB_2D_SRC_SOLID_C0..3, the clear colour packed per
// channel as r2d_clear_value packs it (tu_clear_blit.cc:166-231). The channels a format does not have stay 0 (the
// swizzle > W skip), RGBA order whatever the memory order: RB_2D_DST_INFO's swap places them. Metal hands the colour
// as doubles; an integer target takes it as integers, which must be whole and in range to mean anything.
struct ClearWords {
    uint32_t ifmt;
    uint32_t value[4];
};

uint32_t channelsOf(const FormatInfo& f) {
    switch (f.fmt6) {
    case FMT6_8_UNORM: case FMT6_16_FLOAT: case FMT6_32_UINT: case FMT6_32_FLOAT: case FMT6_16_UNORM: case FMT6_16_UINT: case FMT6_16_SINT: return 1;
    case FMT6_8_8_UNORM: case FMT6_16_16_FLOAT: case FMT6_32_32_FLOAT: return 2;
    case FMT6_5_6_5_UNORM: case FMT6_11_11_10_FLOAT: return 3;
    default: return 4;
    }
}

bool clearWords(const FormatInfo& f, const double colour[4], ClearWords* out, std::string* why) {
    for (int i = 0; i < 4; i++) {
        if (!std::isfinite(colour[i])) {
            return refuse(why, std::string("a clear colour with a non-finite channel (") + "channel " + n(uint32_t(i)) + ") into " + f.name);
        }
    }
    *out = ClearWords{};
    const uint32_t channels = channelsOf(f);
    switch (f.fmt6) {
    case FMT6_A8_UNORM:
        // the one channel is alpha (A8's swizzle is 0, 0, 0, X: r2d_clear_value fills only the channels a swizzle names)
        out->ifmt = R2D_UNORM8;
        out->value[3] = unorm8Of(float(colour[3]));
        return true;
    // (5- and 6-bit channels go through the 2D engine's 8-bit unorm too: turnip's format_to_ifmt picks by the red
    // channel's size, 4, 5 and 8 alike, tu_clear_blit.cc:55-59)
    case FMT6_8_UNORM: case FMT6_8_8_UNORM: case FMT6_8_8_8_8_UNORM: case FMT6_5_6_5_UNORM: case FMT6_5_5_5_1_UNORM:
        out->ifmt = f.srgb ? R2D_UNORM8_SRGB : R2D_UNORM8;
        for (uint32_t i = 0; i < channels; i++) {
            const float linear = float(colour[i]);
            out->value[i] = unorm8Of(f.srgb && i < 3 ? linearToSrgb(linear) : linear);
        }
        return true;
    // (11- and 10-bit float channels through 16-bit float too: turnip's format_to_ifmt picks by the red channel's size)
    case FMT6_16_FLOAT: case FMT6_16_16_FLOAT: case FMT6_16_16_16_16_FLOAT: case FMT6_11_11_10_FLOAT: case FMT6_10_10_10_2_UNORM:
        out->ifmt = R2D_FLOAT16;
        for (uint32_t i = 0; i < channels; i++) out->value[i] = halfOf(float(colour[i]));
        return true;
    case FMT6_32_FLOAT: case FMT6_32_32_FLOAT: case FMT6_32_32_32_32_FLOAT:
        out->ifmt = R2D_FLOAT32;
        for (uint32_t i = 0; i < channels; i++) out->value[i] = fui(float(colour[i]));
        return true;
    case FMT6_32_UINT: case FMT6_32_32_32_32_UINT:
        out->ifmt = R2D_INT32;
        for (uint32_t i = 0; i < channels; i++) {
            const double c = colour[i];
            if (c < 0.0 || c > 4294967295.0 || c != std::floor(c)) {
                return refuse(why, "a clear colour of " + std::to_string(c) + " in channel " + n(i) + " of " + f.name + ": an integer target takes whole numbers 0 to 4294967295");
            }
            out->value[i] = uint32_t(c);
        }
        return true;
    default:
        return refuse(why, std::string("a Clear of ") + f.name + ": the 2D engine's intermediate format for it is not worked out here");
    }
}

// The FS's texture and sampler tables, Gallium's FS_TEX group (fd6_texture.cc:575-687 with SB6_FS_TEX, SP_FS_TEX_*):
// the descriptors of the sampled textures at their Metal indices (64 bytes each; a slot the FS does not sample a zero
// descriptor, Gallium's dummy_view), and at least one sampler descriptor whenever a texture is loaded (16 bytes each, a
// slot without a sampler zeros, dummy_sampler) -- compute's rule (compute.cpp), the table in the pass's kTableFsAt.
// Every prefetch's slots must name a loaded texture and a bound sampler: the prefetch reads them before the FS's
// first instruction, and a slot past the count would be a stale descriptor.
constexpr uint32_t kFsTexConstAt = kTableFsAt;                       // kMaxDrawTextureSlots * 64 = 1024 bytes, 64-aligned
constexpr uint32_t kFsTexSampAt = kTableFsAt + kMaxDrawTextureSlots * 64;  // kMaxDrawTextureSlots * 16 = 256 bytes
// The VS's, the same group into SB6_VS_TEX by CP_LOAD_STATE6_GEOM with SP_VS_TEX_* (fd6_texture.cc's VS_TEX): past the
// FS's, as the VS's own part of the table is the 3D IBO table's (kGfxIboAt) and full with it.
constexpr uint32_t kVsTexConstAt = kFsTexSampAt + kMaxDrawTextureSlots * 16;
constexpr uint32_t kVsTexSampAt = kVsTexConstAt + kMaxDrawTextureSlots * 64;
static_assert(kVsTexConstAt % 64 == 0 && kVsTexSampAt + kMaxDrawTextureSlots * 16 <= kTableFsAt + 4096, "the two stages' tables fit the FS's part of the pass's table");
// ...and past them the copies of the constant ranges bound where the command processor cannot load from (PushedRange::copy)
constexpr uint32_t kConstCopyAt = kVsTexSampAt + kMaxDrawTextureSlots * 16;
constexpr uint32_t kConstCopyEnd = kTableFsAt + 4096;
static_assert(kConstCopyAt % 16 == 0 && kConstCopyAt < kConstCopyEnd, "room for the constant copies, 16-aligned");

// Each range to be copied a place in the table's copy room, in order; one that does not fit is read here instead (its
// buffer's pages are this processor's to read, slowly). False with *why when that buffer is mapped nowhere.
bool placeCopies(std::vector<PushedRange>* ranges, std::vector<uint32_t>* wordPool, uint32_t* at, const Stage& stage, std::string* why) {
    for (PushedRange& r : *ranges) {
        if (!r.copy) continue;
        if (*at + r.units * 16 <= kConstCopyEnd) {
            r.copyAt = *at;
            *at += r.units * 16;
            continue;
        }
        if (r.buffer->contents() == nullptr) {
            return refuse(why, std::string(stageName(stage)) + ": a constant buffer is bound at an address the CP cannot load from (not a multiple of 16), the table has no room to copy it to, and it is mapped nowhere to copy from");
        }
        r.copy = false;
        const uint32_t off = uint32_t(wordPool->size());
        const uint32_t nwords = r.units * 4;
        wordPool->resize(off + nwords);
        r.wordsOff = off;
        r.wordsCount = nwords;
        memcpy(wordPool->data() + off, static_cast<const uint8_t*>(r.buffer->contents()) + r.bufferOffset, 16ull * r.units);
    }
    return true;
}

struct StageTextures {
    uint32_t numTex = 0, numSamp = 0;
    uint32_t texWords[kMaxTextureSlots][16] = {};
    uint32_t sampWords[kMaxTextureSlots][4] = {};
};

const char* elementOf(uint8_t e) { return e == kElemFloat ? "float" : e == kElemUint ? "uint" : e == kElemInt ? "int" : "?"; }

// colour attachment I of a pass in one shape (attachment 0 is the pass's own fields, 1 to 7 its `more`)
struct Attachment {
    const Texture* texture;
    uint32_t level;
    LoadAction load;
    StoreAction store;
    const double* clearColor;
    uint32_t slice = 0;   // the layer, face or depth plane: its memory is that many slices on (Texture::sliceBytes)
    const Texture* resolve = nullptr;   // its resolveTexture and level (ColorAttachment::resolve)
    uint32_t resolveLevel = 0;
};
Attachment attachmentOf(const RenderPass& p, uint32_t i);

// The pass's window: the smallest of its colour attachments at their levels, as Metal's render target size is when they
// differ -- QuartzCore's variable blur draws into a 576 x 80 target beside a 1152 x 160 one it does not write. Each
// attachment keeps its own pitch and base; the window scissor keeps every write inside the smallest.
std::pair<uint32_t, uint32_t> windowOf(const RenderPass& pass) {
    uint32_t w = ~0u, h = ~0u;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        if (a.texture == nullptr || a.level >= a.texture->levels()) continue;
        const TextureLevel L = a.texture->level(a.level);
        w = std::min(w, L.width);
        h = std::min(h, L.height);
    }
    // a pass of depth alone (a shadow map's) is the depth attachment's size; beside colour it is the same size (checkTarget)
    if (pass.depth != nullptr) {
        w = std::min(w, pass.depth->level(pass.depthLevel).width);
        h = std::min(h, pass.depth->level(pass.depthLevel).height);
    }
    return {w, h};
}

// the first attachment the pass has, colour before depth: what a draw's defaults (viewport, the LRZ's format) take
const Texture* firstAttachment(const RenderPass& pass) {
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if (attachmentOf(pass, i).texture != nullptr) return attachmentOf(pass, i).texture;
    }
    return pass.depth;
}

Attachment attachmentOf(const RenderPass& p, uint32_t i) {
    if (i == 0) return Attachment{p.color0, p.level, p.load, p.store, p.clearColor, p.slice, p.resolve, p.resolveLevel};
    const ColorAttachment& c = p.more[i - 1];
    return Attachment{c.texture, c.level, c.load, c.store, c.clearColor, c.slice, c.resolve, c.resolveLevel};
}

bool stageTextures(const Stage& fs, const Bindings& b, const RenderPass& pass, StageTextures* out, std::string* why, const GmemPlan* gmem = nullptr) {
    const Kernel& k = fs.k;
    auto name = [&]() { return std::string(stageName(fs)); };   // (built only for a refusal, DRAW-STATE-PLAN.md A2)
    // the texture table up to the highest slot sampled: an image's slot is an IBO (gfxIbos), and counted here it would
    // make SP_xS_TEX_COUNT larger than NTEX (the fake's hang)
    out->numTex = 0;
    for (uint32_t t = 0; t < k.numTextureSlots && t < kMaxTextureSlots; t++) {
        if (k.textures[t].kind == kTexSampled) out->numTex = t + 1;
    }
    if (out->numTex == 0) {
        if (fs.numSamplerPrefetch != 0) {
            return refuse(why, name() + " prefetches a texture and loads none: ir3's tables disagree");
        }
        return true;
    }
    for (uint32_t t = 0; t < out->numTex; t++) {
        const KernelTexture& kt = k.textures[t];
        if (kt.kind != kTexSampled) continue;
        if (kt.fbTarget != 0) {
            // a framebuffer fetch's slot (compiler.cpp: lowerFbRead): the attachment it reads, at the level the pass draws
            const Attachment a = attachmentOf(pass, kt.fbTarget - 1u);
            if (a.texture == nullptr) {
                return refuse(why, name() + " reads [[color(" + n(kt.fbTarget - 1u) + ")]] through framebuffer fetch and the pass has no colour attachment " +
                                       n(kt.fbTarget - 1u));
            }
            if (a.slice != 0) {
                return refuse(why, name() + " reads [[color(" + n(kt.fbTarget - 1u) + ")]] through framebuffer fetch from slice " + n(a.slice) +
                                       ": a fetch from a layer, face or plane past the first is not served");
            }
            // A multisample attachment is read a sample at a time, as the 2D multisample texture it is (its samples side by
            // side in its tiles: a 2D texel fetch at the pixel reads another place of the picture), by a stage compiled
            // for it (compiler.cpp lowerFbRead: kTexDimMS, txf_ms of the sample the stage runs for)
            const bool msFetch = kt.dim == kTexDimMS;
            if (msFetch != (a.texture->samples() > 1)) {
                return refuse(why, name + " reads [[color(" + n(kt.fbTarget - 1u) + ")]] through framebuffer fetch compiled for " +
                                       (msFetch ? "a multisample" : "a single-sample") + " target, and the attachment has " + n(a.texture->samples()) +
                                       " sample(s): the program is made for the pass's count (hakios_metal_program_new_bitcode_samples)");
            }
            TexConst d = msFetch ? a.texture->sampledDescriptor() : a.texture->levelDescriptor(a.level);
            if (gmem != nullptr) {
                // In a tile the attachment is its bin in GMEM, which the fetch reads where the draws before it in the
                // tile left it (tu_emit_input_attachments' patch for GMEM): GMEM's layout, the bin's width a row, the bin
                // at GMEM's base (0 on this chip: the kernel's GMEM_BASE, as Linux answers for the A650 family) plus the
                // attachment's place; the TP takes the tile's corner off the coordinates (SP_TP_WINDOW_OFFSET). No
                // swap: GMEM holds the components in the RB's order, and the store puts the swap back.
                // A multisample one keeps its descriptor's sample count, its row the bin's width of all its samples
                // (turnip's cpp: the format's bytes times the samples), and is read a sample at a time as in memory.
                d.dword[0] &= ~(A6XX_TEX_CONST_0_TILE_MODE__MASK | A6XX_TEX_CONST_0_SWAP__MASK);
                d.dword[0] |= A6XX_TEX_CONST_0_TILE_MODE(TILE6_2);
                d.dword[2] = A6XX_TEX_CONST_2_TYPE(A6XX_TEX_2D) | A6XX_TEX_CONST_2_PITCH(gmem->binW * a.texture->info().bytesPerPixel * a.texture->samples());
                d.dword[3] = 0;
                d.dword[4] = gmem->base[kt.fbTarget - 1u];
                d.dword[5] &= A6XX_TEX_CONST_5_DEPTH__MASK;
                for (uint32_t w = 6; w < 16; w++) d.dword[w] = 0;
            }
            memcpy(out->texWords[t], d.dword, sizeof d.dword);
            continue;
        }
        if (t >= b.textures.size() || b.textures[t] == nullptr) {
            return refuse(why, name() + ": no texture bound at index " + n(t));
        }
        const Texture* tex = b.textures[t];
        if (kt.isNull || ((b.nullMask >> t) & 1) != 0) {
            // The null texture's slot, bound by the draw (CommandQueue::nullTexture), and sampled in whatever dimension
            // and class the shader asked for it in -- fixed_frag_lph_cph asks as 2D and as 3D through the one slot, and
            // the table has no 17th for a second descriptor. One 2D 1x1 descriptor serves both: on the phone a 3D sample
            // through it reads its one texel as the 2D sample does (probe 9s), so whatever is in that texel is what both read.
            TexConst d = tex->sampledDescriptor();
            memcpy(out->texWords[t], d.dword, sizeof d.dword);
            continue;
        }
        if (!tex->isShaped(kt)) {
            return refuse(why, name() + " samples texture " + n(t) + " as " +
                                   (kt.dim == kTexDim1D ? "1D" : kt.dim == kTexDim2D ? "2D" : kt.dim == kTexDim3D ? "3D" : kt.dim == kTexDimCube ? "a cube" : kt.dim == kTexDimMS ? "2D multisample" : "another kind") +
                                   (kt.isArray ? " array" : "") + " and texture " + n(t) + " is of type " + n(uint32_t(tex->type())) +
                                   ": 1D, 2D, 2D array, 2D multisample, cube and 3D, each as itself, are served in a draw");
        }
        if (kt.element != tex->info().element) {
            return refuse(why, "texture " + n(t) + " is " + tex->info().name + " (" + elementOf(tex->info().element) + "); " + name() + " reads it as texture2d<" +
                                   elementOf(kt.element) + ">");
        }
        // (a texture made without shader-read usage is sampled all the same, as Apple's driver samples it -- Metal's
        // validation layer alone holds a draw to the usage: PosterBoard's downsample_4_frag_lph samples a target it made
        // as a render target only, and the draw was refused; a colour texture's layout here is the same whatever its usage)
        TexConst d = tex->sampledDescriptor();
        memcpy(out->texWords[t], d.dword, sizeof d.dword);
    }
    out->numSamp = 1;
    for (uint32_t m = 0; m < kMaxDrawTextureSlots; m++) {
        if ((k.samplerMask >> m) & 1) out->numSamp = m + 1;
    }
    for (uint32_t m = 0; m < out->numSamp; m++) {
        if (((k.samplerMask >> m) & 1) == 0) continue;
        if (m >= b.samplers.size() || b.samplers[m] == nullptr) {
            // nothing bound: Metal leaves a sample through it undefined, and an uber shader declares samplers a draw does
            // not reach. All-zero words are a valid sampler (nearest, repeat), so what such a slot reads is defined here.
            memset(out->sampWords[m], 0, 16);
            continue;
        }
        memcpy(out->sampWords[m], b.samplers[m]->words, 16);
    }
    if (fs.numSamplerPrefetch > kMaxSamplerPrefetch) {
        return refuse(why, name() + " has " + n(fs.numSamplerPrefetch) + " texture prefetches: ir3 makes at most " + n(kMaxSamplerPrefetch));
    }
    for (uint32_t i = 0; i < fs.numSamplerPrefetch; i++) {
        const SamplerPrefetch& pf = fs.prefetch[i];
        if (pf.bindless != 0) {
            return refuse(why, name() + "'s prefetch " + n(i) + " is bindless: the textures here are SB6_FS_TEX tables");
        }
        if (pf.cmd != TEX_PREFETCH_SAM) {
            return refuse(why, name() + "'s prefetch " + n(i) + " is not a plain sample (TEX_PREFETCH_SAM): no other prefetch is written here");
        }
        if (pf.texId >= out->numTex || k.textures[pf.texId].kind != kTexSampled || ((k.samplerMask >> pf.sampId) & 1) == 0) {
            return refuse(why, name() + "'s prefetch " + n(i) + " samples texture " + n(pf.texId) + " with sampler " + n(pf.sampId) +
                                   ": not a texture and a sampler the FS declares");
        }
    }
    return true;
}

// The UBO descriptors a stage's ldc reads through: one per UBO ir3 counts (num_ubos, the highest constant buffer index
// it addresses plus one; the AIR front end numbers UBOs by Metal's [[buffer(n)]]), the bound buffer past its offset and
// its length in vec4, as fd6_emit_ubos writes them (fd6_const.cc:284-295). ir3 counts num_ubos as one past the highest
// block an ldc still reads (track_ubo_use, ir3_nir_analyze_ubo_ranges.c:252-263), so that one must be bound; an index
// below it may be one no ldc reads (QuartzCore's path_blit_vert_lph reads 1 and 2 and leaves 0 unbound), and an
// unbound one there gets a descriptor of size 0, which the ldc's bound check turns into zeros, rather than whatever
// the block held.
bool uboDescriptors(const Stage& s, const Bindings& b, uint64_t program, std::vector<uint32_t>* out, std::string* why) {
    auto name = [&s]() { return std::string(stageName(s)); };   // (built only for a refusal: a string a draw is an allocation a draw)
    out->clear();
    for (uint32_t u = 0; u < s.k.numUbos; u++) {
        if (s.k.constantDataUbo != 0 && u == s.k.constantDataUbo - 1) {
            // the constant data, where the program's words were uploaded (they carry it at constantDataOffset)
            uint32_t d[2];
            uboDescriptor(program + s.k.constantDataOffset, (s.k.constantDataSize + 15) / 16, d);
            out->push_back(d[0]);
            out->push_back(d[1]);
            continue;
        }
        if (u >= b.buffers.size() || b.buffers[u].buffer == nullptr) {
            if (u + 1 == s.k.numUbos) {
                return refuse(why, name() + ": no buffer bound at index " + n(u) + " (a constant buffer it indexes)");
            }
            out->push_back(0);
            out->push_back(0);
            continue;
        }
        const Binding& x = b.buffers[u];
        // a multiple of 4, Metal's rule for a constant buffer's offset on iOS: probe 9o2 measured the ldc reading from
        // the descriptor's address as given at offsets 4, 8 and 120, not rounded to a vec4
        if (x.offset % 4 != 0 || x.offset > x.buffer->length()) {
            return refuse(why, name() + ": buffer " + n(u) + ": offset " + n(x.offset) + " is not a multiple of 4 inside it");
        }
        const uint64_t vec4s = (x.buffer->length() - x.offset + 15) / 16;
        uint32_t d[2];
        uboDescriptor(x.buffer->gpuAddress() + x.offset, uint32_t(std::min<uint64_t>(vec4s, kUboMaxVec4)), d);
        out->push_back(d[0]);
        out->push_back(d[1]);
    }
    return true;
}

// The 3D IBO table's slots (kGfxIboAt): a device buffer the VS and the FS both address at a Metal index must be the same
// binding in both. Each slot below a stage's SSBO count is a buffer view over the bound buffer past its offset
// (compute's bufferIbo, 32-bit elements), every one of them bound; each slot from there to its IBO count an image, the
// texture's storage view at [[texture(slot - numSsbos)]] as compute's are, or the table's hole for an index the stage
// samples or leaves alone (ir3 counts images up to the highest index).
struct GfxIbos {
    uint32_t count = 0;
    uint32_t words[kMaxGfxIbos][16] = {};
};

// the texture at Metal index I that STAGE loads or stores as an image: the shape, class and usage its instructions
// take, linear rows (compute.cpp's boundTexture, the same rules)
bool drawImage(const Stage& s, const Bindings& b, uint32_t i, const Texture** out, std::string* why) {
    const KernelTexture& t = s.k.textures[i];
    auto name = [&]() { return std::string(stageName(s)); };   // (built only for a refusal, DRAW-STATE-PLAN.md A2)
    if (i >= b.textures.size() || b.textures[i] == nullptr) {
        return refuse(why, name() + ": no texture bound at index " + n(i) + " (an image it stores to or loads from)");
    }
    const Texture* tex = b.textures[i];
    const bool storable = tex->type() == TextureType::k2D || tex->type() == TextureType::k2DArray || tex->type() == TextureType::k3D;
    if (!tex->isShaped(t) || !storable) {
        return refuse(why, name() + " addresses texture " + n(i) + " as an image of another shape; texture " + n(i) + " is of type " + n(uint32_t(tex->type())) +
                               ": a draw stores into 2D, 2D-array and 3D textures, each as itself");
    }
    if (t.element != tex->info().element) {
        return refuse(why, "texture " + n(i) + " is " + tex->info().name + " (" + elementOf(tex->info().element) + "); " + name() + " stores through it as texture2d<" +
                               elementOf(t.element) + ">");
    }
    if (tex->compressed()) {
        // (before A7XX nothing stores or loads UBWC through the IBO path, turnip's ubwc_possible, tu_image.cc:376-387)
        return refuse(why, name() + " addresses texture " + n(i) + " as an image, and it is compressed: an image is loaded and stored through linear rows alone on this GPU");
    }
    // (shader-write usage is not asked for, as in a dispatch (compute.cpp): Metal does not hold a draw to it; the
    // compressed refusal above is what a store needs)
    if (t.read && (tex->usage() & kTextureUsageRead) == 0) {
        return refuse(why, "texture " + n(i) + " was made without shader-read usage; " + name() + " loads from it");
    }
    *out = tex;
    return true;
}

bool gfxIbos(const Stage& vs, const Bindings& vsb, const Stage& fs, const Bindings& fsb, uint32_t fsBase, uint64_t table, GfxIbos* out, std::string* why) {
    const Binding* chosen[kMaxGfxIbos] = {};
    for (const auto& [s, b] : {std::pair<const Stage*, const Bindings*>{&vs, &vsb}, {&fs, &fsb}}) {
        // the FS was compiled with its [[buffer(n)]] at slot FS_BASE + n (Program::fsIboBase): the slots under it are
        // the VS's, and its own index is the slot less the base
        const uint32_t base = s == &fs ? fsBase : 0;
        // its images after its buffers (checkStage holds them inside the table)
        for (uint32_t tableSlot = std::max(base, s->k.numSsbos); tableSlot < gfxIboCount(s->k); tableSlot++) {
            const uint32_t i = tableSlot - s->k.numSsbos;
            TexConst d{};
            if (i < kMaxTextureSlots && s->k.textures[i].kind == kTexImage) {
                const Texture* tex = nullptr;
                if (!drawImage(*s, *b, i, &tex, why)) {
                    return false;
                }
                d = tex->storageDescriptor();
            } else {
                d = bufferIbo(table + kTableHoleAt, 1);
            }
            memcpy(out->words[tableSlot], d.dword, sizeof d.dword);
            out->count = std::max(out->count, tableSlot + 1);
        }
        for (uint32_t tableSlot = base; tableSlot < s->k.numSsbos; tableSlot++) {
            const uint32_t slot = tableSlot - base;
            if (slot >= b->buffers.size() || b->buffers[slot].buffer == nullptr) {
                // ir3 counts SSBOs by the highest one the function declares, not by the ones it reaches
                // (shader_info.num_ssbos), so an unbound slot may be one no instruction reads, as mask_color_fragment's
                // 1 is. Every unbound slot, the highest too, gets turnip's null descriptor (all zeros,
                // tu_descriptor_set.cc's nullDescriptor), which a load reads as 0 and a store leaves alone, never another
                // binding's memory. The highest was refused once, for being the one a read cannot be told from; but a
                // read the draw never makes is what an Apple GPU leaves unbound as well: VFX's particle_quad_vert
                // addresses prev_next [[buffer(13)]] only for ribbons, and binds it only for them -- refused, every
                // particle draw of WeatherUI's skies (clouds, stars, rain) was dropped.
                out->count = std::max(out->count, tableSlot + 1);
                continue;
            }
            const Binding& x = b->buffers[slot];
            if (x.offset % 4 != 0 || x.offset >= x.buffer->length()) {
                return refuse(why, std::string(stageName(*s)) + ": buffer " + n(slot) + ": offset " + n(x.offset) + " is not a multiple of 4 inside it");
            }
            if (chosen[tableSlot] != nullptr && (chosen[tableSlot]->buffer != x.buffer || chosen[tableSlot]->offset != x.offset)) {
                return refuse(why, "the vertex and fragment stages bind different device buffers at table slot " + n(tableSlot) +
                                       ": the 3D pipeline has one IBO table for both");
            }
            if (chosen[tableSlot] == nullptr) {
                chosen[tableSlot] = &x;
                const uint64_t elements = (x.buffer->length() - x.offset) / 4;
                if (elements >= (1ull << 30)) {
                    return refuse(why, "buffer " + n(slot) + " is longer than a descriptor counts");
                }
                TexConst d = bufferIbo(x.buffer->gpuAddress() + x.offset, uint32_t(elements));
                memcpy(out->words[tableSlot], d.dword, sizeof d.dword);
            }
            out->count = std::max(out->count, tableSlot + 1);
        }
    }
    return true;
}

// Colour attachment 0's blend as RB_MRT_CONTROL[0] and RB_MRT_BLEND_CONTROL[0] hold it (tu6_emit_blend,
// tu_pipeline.cc:2975-3063): MTLBlendOperation's numbers are VkBlendOp's, which turnip passes through as the opcode
// (tu6_blend_op, tu_util.h:288-291); MTLBlendFactor goes through the table below onto adreno_rb_blend_factor, the
// way tu6_blend_factor maps Vulkan's (tu_util.h:246-271); MTLColorWriteMask's bits run Red 8 .. Alpha 1, the
// component enable's Red 1 .. Alpha 8.
struct BlendWords {
    bool enabled;
    uint32_t mrtControl, mrtBlendControl;
};

bool blendWords(const ColorBlend& b, const FormatInfo& f, BlendWords* out, std::string* why) {
    static const adreno_rb_blend_factor kFactor[] = {
        FACTOR_ZERO, FACTOR_ONE, FACTOR_SRC_COLOR, FACTOR_ONE_MINUS_SRC_COLOR, FACTOR_SRC_ALPHA, FACTOR_ONE_MINUS_SRC_ALPHA,
        FACTOR_DST_COLOR, FACTOR_ONE_MINUS_DST_COLOR, FACTOR_DST_ALPHA, FACTOR_ONE_MINUS_DST_ALPHA, FACTOR_SRC_ALPHA_SATURATE,
        FACTOR_CONSTANT_COLOR, FACTOR_ONE_MINUS_CONSTANT_COLOR, FACTOR_CONSTANT_ALPHA, FACTOR_ONE_MINUS_CONSTANT_ALPHA,
        // 15 to 18, the second source colour of dual-source blending ([[color(0), index(1)]]), as tu6_blend_factor maps them
        FACTOR_SRC1_COLOR, FACTOR_ONE_MINUS_SRC1_COLOR, FACTOR_SRC1_ALPHA, FACTOR_ONE_MINUS_SRC1_ALPHA,
    };
    if (b.writeMask > 0xf) {
        return refuse(why, "a colour write mask of " + n(b.writeMask) + ": MTLColorWriteMask has the four bits Red 8, Green 4, Blue 2, Alpha 1");
    }
    uint32_t components = 0;
    for (uint32_t c = 0; c < 4; c++) {
        if (b.writeMask & (8u >> c)) components |= 1u << c;
    }
    *out = BlendWords{};
    out->enabled = b.enabled;
    out->mrtControl = rbMrtControl(components);
    if (!b.enabled) {
        return true;   // RB_MRT_BLEND_CONTROL 0 as turnip writes it for an attachment that does not blend
    }
    if (f.element != kElemFloat) {
        return refuse(why, std::string("blending into ") + f.name + ": an integer format has no blend (Metal refuses the pipeline too)");
    }
    const uint32_t factors[4] = {b.srcRgb, b.dstRgb, b.srcAlpha, b.dstAlpha};
    static const char* const kWhich[4] = {"source RGB", "destination RGB", "source alpha", "destination alpha"};
    for (int i = 0; i < 4; i++) {
        if (factors[i] > 18) {
            return refuse(why, std::string("the ") + kWhich[i] + " blend factor " + n(factors[i]) + ": MTLBlendFactor runs 0 to 18");
        }
    }
    if (b.rgbOp > 4 || b.alphaOp > 4) {
        return refuse(why, "blend operation " + n(b.rgbOp > 4 ? b.rgbOp : b.alphaOp) + ": MTLBlendOperation runs Add 0 to Max 4");
    }
    out->mrtControl |= A6XX_RB_MRT_CONTROL_BLEND | A6XX_RB_MRT_CONTROL_BLEND2;
    out->mrtBlendControl = A6XX_RB_MRT_BLEND_CONTROL_RGB_SRC_FACTOR(kFactor[b.srcRgb]) |
                           A6XX_RB_MRT_BLEND_CONTROL_RGB_BLEND_OPCODE(a3xx_rb_blend_opcode(b.rgbOp)) |
                           A6XX_RB_MRT_BLEND_CONTROL_RGB_DEST_FACTOR(kFactor[b.dstRgb]) |
                           A6XX_RB_MRT_BLEND_CONTROL_ALPHA_SRC_FACTOR(kFactor[b.srcAlpha]) |
                           A6XX_RB_MRT_BLEND_CONTROL_ALPHA_BLEND_OPCODE(a3xx_rb_blend_opcode(b.alphaOp)) |
                           A6XX_RB_MRT_BLEND_CONTROL_ALPHA_DEST_FACTOR(kFactor[b.dstAlpha]);
    return true;
}

// The fill itself, between the pass begin and the draw state (clear_sysmem_attachment, tu_clear_blit.cc:4402-4444,
// with r2d_setup_common :455-521, r2d_coords :145-163, r2d_clear_value, r2d_dst :396-413, r2d_run :551-570): the
// render area is the whole target, as a Metal Clear covers the attachment whatever the scissor. Then what
// tu_clear_sysmem_attachment does after it (:4480-4489): the colour CCU cleaned (PC_CCU_FLUSH_COLOR_TS in the
// 4-word form, waited for, as the tail does it) and invalidated, a WFI -- so that the draw's colour writes, which go
// through the same CCU, start after the fill landed.
void fillStream(pm4::Stream& stream, const Texture& target, const ClearWords& c, a6xx_tile_mode tile, uint32_t level = 0, uint32_t slice = 0) {
    const FormatInfo& f = target.info();
    const TextureLevel L = target.level(level);
    // (a multisample target is filled as the wider texture its memory is: every sample of every pixel the colour. A tiled
    // one -- a multisample depth -- whole rows of its pitch and its rows to 16: the fill is one value, so covering every
    // byte of the layout is right however its tiles order the samples)
    const bool wholeLayout = tile != TILE6_LINEAR && target.samples() > 1;
    const uint32_t W = wholeLayout ? uint32_t(L.pitch / f.bytesPerPixel) : L.width * target.samples();
    const uint32_t H = wholeLayout ? (L.height + 15) / 16 * 16 : L.height;
    const uint64_t at = target.levelAddress(level) + (slice != 0 ? uint64_t(slice) * target.sliceBytes() : 0);
    const uint32_t blit = rb2dBlitCntlClear(colorFmt(f), c.ifmt);
    reg(stream, REG_A6XX_RB_2D_UNKNOWN_8C01, 0);
    reg(stream, REG_A6XX_RB_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_GRAS_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_SP_2D_DST_FORMAT, sp2dDstFormat(colorFmt(f), f.element == kElemInt, f.element == kElemUint, f.srgb));
    regs(stream, REG_A6XX_GRAS_2D_DST_TL, {regXY(0, 0), regXY(W - 1, H - 1)});
    regs(stream, REG_A6XX_RB_2D_SRC_SOLID_C0, {c.value[0], c.value[1], c.value[2], c.value[3]});
    if (target.compressed()) {
        // a UBWC target filled as turnip clears one in sysmem (clear_sysmem_attachment through r2d_dst, tu_clear_blit.cc:
        // 396-413, over fdl6_view_init's RB_2D_DST_INFO): TILE6_3, WZYX, FLAGS, and its flag buffer, which the 2D engine
        // writes with the data
        regs(stream, REG_A6XX_RB_2D_DST_INFO, {rb2dDstInfo(colorFmt(f), TILE6_3, WZYX, f.srgb) | A6XX_RB_2D_DST_INFO_FLAGS, uint32_t(at), uint32_t(at >> 32),
                                                A6XX_RB_2D_DST_PITCH(uint32_t(L.pitch))});
        regs(stream, REG_A6XX_RB_2D_DST_FLAGS, {uint32_t(target.flagAddress()), uint32_t(target.flagAddress() >> 32), A6XX_RB_2D_DST_FLAGS_PITCH(target.flagPitch())});
    } else {
        regs(stream, REG_A6XX_RB_2D_DST_INFO, {rb2dDstInfo(colorFmt(f), tile, f.swap, f.srgb), uint32_t(at), uint32_t(at >> 32), A6XX_RB_2D_DST_PITCH(uint32_t(L.pitch))});
        regs(stream, REG_A6XX_RB_2D_DST_FLAGS, {0, 0, 0});
    }
    command1(stream, CP_BLIT, cpBlit0(BLIT_OP_SCALE));
}

void clearStream(pm4::Stream& stream, const Texture& target, const ClearWords& c, uint64_t ts, uint32_t level = 0, uint32_t slice = 0) {
    fillStream(stream, target, c, TILE6_LINEAR, level, slice);
    eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, ts, kClearFlushValue, false);
    waitForWord(stream, ts, kClearFlushValue);
    event(stream, PC_CCU_INVALIDATE_COLOR);
    stream.waitForIdle();
}

// A depth Clear: the same fill into the depth texture as Z32_FLOAT is cleared (r2d_clear_value's R2D_FLOAT32 branch:
// the depth's float bits in SOLID_C0; the 2D engine sees FMT6_32_FLOAT, TILE6_3 as the image is laid out), then what
// tu_clear_sysmem_attachment does after a depth clear (tu_clear_blit.cc:4480-4483): the colour CCU cleaned -- the 2D
// engine writes through it -- and the depth CCU cleaned and invalidated, so the draw's depth test reads the fill
void depthClearStream(pm4::Stream& stream, const Texture& depth, double clearDepth, uint64_t table, uint32_t level = 0, uint32_t slice = 0) {
    ClearWords c{};
    c.ifmt = R2D_FLOAT32;
    c.value[0] = fui(float(clearDepth));
    fillStream(stream, depth, c, TILE6_3, level, slice);
    eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, table + kTableDepthClearFlushAt, kDepthClearFlushValue, false);
    waitForWord(stream, table + kTableDepthClearFlushAt, kDepthClearFlushValue);
    eventTimestamp(stream, PC_CCU_FLUSH_DEPTH_TS, table + kTableDepthClearDepthFlushAt, kDepthClearDepthFlushValue, false);
    waitForWord(stream, table + kTableDepthClearDepthFlushAt, kDepthClearDepthFlushValue);
    event(stream, PC_CCU_INVALIDATE_DEPTH);
    stream.waitForIdle();
}

// A stencil Clear: the S8 plane filled as an 8-bit integer image (r2d_clear_value's S8_UINT branch: the value in
// SOLID_C0, FMT6_8_UINT through R2D_INT8, TILE6_3 as the plane is laid out), then the colour CCU and the depth CCU
// cleaned -- the depth CCU holds stencil -- and the depth one invalidated, as depthClearStream does
void stencilClearStream(pm4::Stream& stream, const Texture& t, uint32_t value, uint64_t table, uint32_t level) {
    // (a multisample plane is filled whole, as fillStream fills a multisample depth: every byte of its pitch and its rows
    // to 32, which its layout counts, the one value covering every sample however the tiles order them)
    const bool whole = t.samples() > 1;
    const uint32_t W = whole ? uint32_t(t.stencilPitch(level)) : t.level(level).width;
    const uint32_t H = whole ? (t.height() + 31) / 32 * 32 : t.level(level).height;
    const uint32_t blit = rb2dBlitCntlClear(FMT6_8_UINT, R2D_INT8);
    const uint64_t at = t.gpuAddress() + t.stencilOffset(level);
    reg(stream, REG_A6XX_RB_2D_UNKNOWN_8C01, 0);
    reg(stream, REG_A6XX_RB_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_GRAS_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_SP_2D_DST_FORMAT, sp2dDstFormat(FMT6_8_UINT, false, true, false));
    regs(stream, REG_A6XX_GRAS_2D_DST_TL, {regXY(0, 0), regXY(W - 1, H - 1)});
    regs(stream, REG_A6XX_RB_2D_SRC_SOLID_C0, {value & 0xffu, 0, 0, 0});
    regs(stream, REG_A6XX_RB_2D_DST_INFO, {rb2dDstInfo(FMT6_8_UINT, TILE6_3, WZYX, false), uint32_t(at), uint32_t(at >> 32), A6XX_RB_2D_DST_PITCH(uint32_t(t.stencilPitch(level)))});
    regs(stream, REG_A6XX_RB_2D_DST_FLAGS, {0, 0, 0});
    command1(stream, CP_BLIT, cpBlit0(BLIT_OP_SCALE));
    eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, table + kTableStencilClearFlushAt, kStencilClearFlushValue, false);
    waitForWord(stream, table + kTableStencilClearFlushAt, kStencilClearFlushValue);
    eventTimestamp(stream, PC_CCU_FLUSH_DEPTH_TS, table + kTableStencilClearDepthFlushAt, kStencilClearDepthFlushValue, false);
    waitForWord(stream, table + kTableStencilClearDepthFlushAt, kStencilClearDepthFlushValue);
    event(stream, PC_CCU_INVALIDATE_DEPTH);
    stream.waitForIdle();
}

// the depth attachment's Clear and the stencil attachment's, each when asked for (tu_clear_sysmem_attachment, each aspect in turn)
// (SKIP's bits kGmemClearDepthBit and kGmemClearStencilBit: cleared in the tiles instead, encodeGmem)
void zsClears(pm4::Stream& stream, const RenderPass& pass, uint64_t table, uint32_t skip = 0) {
    if (pass.depth != nullptr && pass.depthLoad == LoadAction::kClear && !((skip >> kGmemClearDepthBit) & 1)) {
        depthClearStream(stream, *pass.depth, pass.clearDepth, table, pass.depthLevel, pass.depthSlice);
    }
    if (pass.stencil != nullptr && pass.stencilLoad == LoadAction::kClear && !((skip >> kGmemClearStencilBit) & 1)) {
        stencilClearStream(stream, *pass.stencil, pass.clearStencil, table, pass.depthLevel);
    }
}

// gl_frag_result / gl_varying_slot numbers the Stage tables carry (Mesa shader_enums.h:987): FRAG_RESULT_DATA0 is 4
constexpr uint8_t kFragResultData0 = 4;


// the table word attachment I's Clear waits on (render.hpp: kTableMoreClearFlushAt says why each has its own)
uint64_t clearFlushAt(uint64_t table, uint32_t i) { return table + (i == 0 ? kTableClearFlushAt : kTableMoreClearFlushAt + 4 * (i - 1)); }

// The colour targets and the pass's actions, for a draw and for a pass with no draw alike; the colour of a Clear is
// packed apart (clearWords), since only a Clear has one. Every attachment set is held to the same rules, and those past
// 0 to attachment 0's size: the window is one rectangle for all of them.
bool checkTarget(const RenderPass& pass, std::string* why) {
    if (firstAttachment(pass) == nullptr) {
        return refuse(why, "a render pass with no attachment at all: nothing to draw into");
    }
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        if (a.texture == nullptr) continue;
        const Texture& t = *a.texture;
        const FormatInfo& f = t.info();
        // (attachment 0's sentences are the ones a single target always had; a later one's name its index)
        // (made only for a refusal: three strings for each attachment were three allocations every draw)
        const auto which = [&] { return "colour attachment " + n(i); };
        const auto of = [&] { return i == 0 ? std::string() : " of " + which(); };
        const auto at = [&] { return i == 0 ? std::string() : which() + ": "; };
        if ((t.usage() & kTextureUsageRenderTarget) == 0) {
            return refuse(why, "the " + n(t.width()) + " x " + n(t.height()) + " " + f.name + " texture" + of() +
                                   " was made without render-target usage (MTLTextureUsageRenderTarget, 4); a draw needs it");
        }
        if (t.type() != TextureType::k2D && t.type() != TextureType::k2DMultisample && t.type() != TextureType::k2DArray && t.type() != TextureType::kCube &&
            t.type() != TextureType::k3D && t.type() != TextureType::kCubeArray) {
            return refuse(why, at() + "a colour attachment of texture type " + n(uint32_t(t.type())) +
                                   ": 2D (2), 2D multisample (4), a 2D array's layer (3), a cube's or cube array's face (5, 6) and a 3D texture's plane (7) are served");
        }
        // a slice of a 2D array, a cube (array) or a 3D texture (Texture::depth() counts them all: layers, faces, planes)
        const uint32_t slices = (t.type() == TextureType::k2DArray || t.type() == TextureType::kCube || t.type() == TextureType::kCubeArray ||
                                 t.type() == TextureType::k3D) ? t.depth() : 1;
        if (a.slice >= slices) {
            return refuse(why, at() + "slice " + n(a.slice) + " of a texture of " + n(slices));
        }
        if (!rbMrtPitchValid(uint32_t(t.bytesPerRow())) || t.buffer()->length() >= (1ull << 32)) {
            return refuse(why, at() + "the target's pitch of " + n(t.bytesPerRow()) + " bytes or its " + n(t.buffer()->length()) +
                                   " bytes do not fit RB_MRT_PITCH / RB_MRT_ARRAY_PITCH");
        }
        if (a.load != LoadAction::kLoad && a.load != LoadAction::kDontCare && a.load != LoadAction::kClear) {
            return refuse(why, at() + "load action " + n(uint32_t(a.load)) + ": MTLLoadAction is DontCare (0), Load (1) or Clear (2)");
        }
        // DontCare is served as a Store: in sysmem the RB writes the target's memory as it draws, and what DontCare
        // allows -- the contents undefined after the pass -- includes keeping them
        if (a.store != StoreAction::kStore && a.store != StoreAction::kDontCare) {
            return refuse(why, at() + "store action " + n(uint32_t(a.store)) + ": Store (1) and DontCare (0) are served");
        }
        if (f.depth) {
            return refuse(why, std::string("a ") + f.name + " texture as " + which() + ": a depth format is the depth attachment's");
        }
        if (a.level >= t.levels()) {
            return refuse(why, which() + " names mip level " + n(a.level) + " of a texture of " + n(t.levels()));
        }
        if (t.samples() != firstAttachment(pass)->samples()) {
            return refuse(why, which() + " has " + n(t.samples()) + " sample(s) beside another attachment's " + n(firstAttachment(pass)->samples()) +
                                   ": a pass's attachments share one sample count");
        }
        // (attachments of different sizes are Metal's to allow: the window is the smallest of them, windowOf below)
    }
    if (pass.depth != nullptr) {
        const Texture& d = *pass.depth;
        if (!d.info().depth) {
            return refuse(why, std::string("a ") + d.info().name + " texture as the depth attachment: a depth format is required");
        }
        if (d.samples() != firstAttachment(pass)->samples()) {
            return refuse(why, "a depth attachment of " + n(d.samples()) + " sample(s) beside colour of " + n(firstAttachment(pass)->samples()) +
                                   ": a pass's attachments share one sample count");
        }
        if ((d.usage() & kTextureUsageRenderTarget) == 0) {
            return refuse(why, "the depth texture was made without render-target usage (MTLTextureUsageRenderTarget, 4)");
        }
        const Attachment c = attachmentOf(pass, 0).texture != nullptr ? attachmentOf(pass, 0) : Attachment{nullptr, 0, LoadAction::kLoad, StoreAction::kStore, nullptr, 0};
        if (pass.depthLevel >= d.levels()) {
            return refuse(why, "the depth attachment names mip level " + n(pass.depthLevel) + " of a texture of " + n(d.levels()));
        }
        if (pass.stencil != nullptr && pass.depthLevel != 0) {
            return refuse(why, "a stencil attachment at mip level " + n(pass.depthLevel) + ": a depth-stencil texture's S8 plane is laid out for level 0 "
                               "alone (texture.cpp, textureBytes)");
        }
        const TextureLevel DL = d.level(pass.depthLevel);
        // a depth larger than the colour is drawn in the colour's window (windowOf: the smallest attachment): Metal's
        // validation asks for one size, and sokol hands Apple's Metal a level-0 depth beside a smaller colour level
        // (its depth attachment never names a level), which Apple's GPUs draw. A smaller depth would leave pixels of
        // the window without one.
        if (c.texture != nullptr && (DL.width < c.texture->level(c.level).width || DL.height < c.texture->level(c.level).height)) {
            return refuse(why, "a " + n(DL.width) + " x " + n(DL.height) + " depth attachment (level " + n(pass.depthLevel) + ") beside a " +
                                   n(c.texture->level(c.level).width) + " x " + n(c.texture->level(c.level).height) + " colour attachment (level " + n(c.level) +
                                   "): a depth attachment smaller than the colour leaves pixels without one");
        }
        if ((d.bytesPerRow() >> A6XX_RB_DEPTH_BUFFER_PITCH__SCALE) > A6XX_RB_DEPTH_BUFFER_PITCH__MASK || d.buffer()->length() >= (1ull << 32)) {
            return refuse(why, "the depth texture's pitch of " + n(d.bytesPerRow()) + " bytes or its " + n(d.buffer()->length()) +
                                   " bytes do not fit RB_DEPTH_BUFFER_PITCH / ARRAY_PITCH");
        }
        // (a depth array's layer, one of its own; anything else has the one)
        const uint32_t depthLayers = d.type() == TextureType::k2DArray ? d.depth() : 1;
        if (pass.depthSlice >= depthLayers) {
            return refuse(why, "depth slice " + n(pass.depthSlice) + " of a depth texture of " + n(depthLayers) + " layer(s)");
        }
        if (pass.depthLoad != LoadAction::kLoad && pass.depthLoad != LoadAction::kDontCare && pass.depthLoad != LoadAction::kClear) {
            return refuse(why, "depth load action " + n(uint32_t(pass.depthLoad)) + ": MTLLoadAction is DontCare (0), Load (1) or Clear (2)");
        }
        if (pass.depthStore != StoreAction::kStore && pass.depthStore != StoreAction::kDontCare) {
            return refuse(why, "depth store action " + n(uint32_t(pass.depthStore)) + ": DontCare (0) and Store (1) are served");
        }
        if (pass.depthLoad == LoadAction::kClear && !(pass.clearDepth >= 0.0 && pass.clearDepth <= 1.0)) {
            return refuse(why, "a clear depth of " + std::to_string(pass.clearDepth) + ": Metal's clearDepth is 0 to 1");
        }
    }
    if (pass.stencil != nullptr) {
        if (pass.stencil != pass.depth || !pass.stencil->info().stencil) {
            return refuse(why, "a stencil attachment that is not the depth attachment's own Depth32Float_Stencil8 texture: the S8 plane of that one texture is what is served");
        }
        if (pass.stencilLoad != LoadAction::kLoad && pass.stencilLoad != LoadAction::kDontCare && pass.stencilLoad != LoadAction::kClear) {
            return refuse(why, "stencil load action " + n(uint32_t(pass.stencilLoad)) + ": MTLLoadAction is DontCare (0), Load (1) or Clear (2)");
        }
        if (pass.stencilStore != StoreAction::kStore && pass.stencilStore != StoreAction::kDontCare) {
            return refuse(why, "stencil store action " + n(uint32_t(pass.stencilStore)) + ": DontCare (0) and Store (1) are served");
        }
    }
    return true;
}

// the Clear words of every set attachment that asks for a Clear (the rest left zero)
bool clearsOf(const RenderPass& pass, ClearWords out[kMaxColorOutputs], std::string* why) {
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        out[i] = ClearWords{};
        if (a.texture != nullptr && a.load == LoadAction::kClear && !clearWords(a.texture->info(), a.clearColor, &out[i], why)) {
            return i == 0 ? false : refuse(why, "colour attachment " + n(i) + ": " + *why);
        }
    }
    return true;
}

bool anyColorClear(const RenderPass& pass) {
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        if (a.texture != nullptr && a.load == LoadAction::kClear) return true;
    }
    return false;
}

// the fills, attachment by attachment as turnip clears them (tu_clear_sysmem_attachment per attachment), each waited for
// on its own word
void clearAll(pm4::Stream& stream, const RenderPass& pass, const ClearWords c[kMaxColorOutputs], uint64_t table, uint32_t skip = 0) {
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        if (a.texture != nullptr && a.load == LoadAction::kClear && !((skip >> i) & 1)) clearStream(stream, *a.texture, c[i], clearFlushAt(table, i), a.level, a.slice);
    }
}

// the table's words the stream addresses, zeroed before the GPU sees them
void tableStart(uint8_t* tableCpu, bool borderAndHole = true) {
    memset(tableCpu + kTableTimestampsAt, 0, kTableZeroedBytes);   // the tail's and the clears' values: 0 until the events write them
    if (borderAndHole) {
        writeBorderColors(tableCpu + kTableBorderColorAt);     // the entries a sampler's BCOLOR names (the batch start points the TP here)
        memset(tableCpu + kTableHoleAt, 0, 64);
    }
}

// steps 1 to 3 of a pass: the batch start, the CCU set to sysmem, the pass begin -- what a draw and a Clear without a
// draw both need before the 2D engine or the 3D pipe writes the target
void passStart(pm4::Stream& stream, uint32_t W, uint32_t H, uint64_t table, const Options& o, bool draw3d = false) {
    if (stream.gen7()) {
        // (a 3D batch opens with CP_SET_MODE 0, as fd6_emit_restore and the A6XX path do: no binning mode left by another owner)
        if (o.batchStart && draw3d) crumb(stream, kTraceEntry);
        if (o.batchStart && draw3d) command1(stream, CP_SET_MODE, 0);
        if (o.batchStart && draw3d) crumb(stream, kTraceSetMode);
        if (o.batchStart) gen7::batchStart(stream);
        // A Clear alone: the 2D path, independent of A6xx render/GMEM state. Shared 2D fields keep MUTABLEEN/INDIRECT
        // clear; their formats are explicit.
        if (!draw3d) {
            if (!o.batchStart) reg(stream, REG_A6XX_SP_FS_CTRL_REG0, 0);
            command1(stream, CP_SET_MARKER, setMarker0(RM6_DIRECT_RENDER));
            return;
        }
        // A pass with draws: freedreno's A7XX batch start and sysmem pass begin, as it wrote them for FD730
        // (gen7.cpp; device-info/2026-11-08-initial/metal-a730-draw/tri.txt). RB_CCU_CNTL2 is batchStart's.
        if (o.batchStart) crumb(stream, kTraceGen7Start);
        if (o.batchStart) gen7::drawStatic(stream, table + kTableBorderColorAt, gA730Trace);
        if (o.batchStart) crumb(stream, kTraceBatchStart);
        if (o.passBegin) {
            gen7::sysmemPassBegin(stream, W, H);
        } else if (o.marker) {
            command1(stream, CP_SET_MARKER, setMarker0(RM6_DIRECT_RENDER));
        }
        crumb(stream, kTracePassBegin);
        return;
    }
    // 1. batch start: fd6_emit_restore (fd6_emit.cc:1090-1160) with turnip's tu6_init_hw as the second witness
    // (tu_cmd_buffer.cc:1584-1660): CP_SET_MODE 0; the three invalidates (fd6_cache_inv, fd6_emit.h:271-276; turnip's A6XX
    // path has CACHE_INVALIDATE alone, the kernel already emits both CCU invalidates per submit); HLSQ_INVALIDATE_CMD;
    // a WFI; the static tables a6xx.hpp documents, in Gallium's order; CP_SET_DRAW_STATE disable-all (no state
    // group is left pending by a previous owner of the GPU, and r3d needs none active: tu_clear_blit.cc:3960-3967); the
    // 32 VFD_FETCH sizes zeroed so a stale BASE is never fetched; the two border colour bases at the table's zero entry.
    // Where the two witnesses' tables differ the table keeps fd6's (SP_FLOAT_CNTL F16_NO_INF, GRAS_UNKNOWN_8110 2);
    // both are --bisect items the lead must run.
    if (o.batchStart) {
        command1(stream, CP_SET_MODE, 0);
        event(stream, PC_CCU_INVALIDATE_COLOR);
        event(stream, PC_CCU_INVALIDATE_DEPTH);
        event(stream, CACHE_INVALIDATE);
        reg(stream, REG_A6XX_HLSQ_INVALIDATE_CMD, hlsqInvalidateCmdAll());
        stream.waitForIdle();
        for (const RegWrite& w : kStaticState) reg(stream, w.reg, w.value);
        {
            uint32_t w[3] = {setDrawState0(0, CP_SET_DRAW_STATE__0_DISABLE_ALL_GROUPS, 0), 0, 0};
            stream.packet(CP_SET_DRAW_STATE, w, 3);
        }
        for (const RegWrite& w : kStaticStateAfterDrawState) reg(stream, w.reg, w.value);
        for (uint32_t i = 0; i < kVfdFetchCount; i++) reg(stream, vfdFetchSize(i), 0);
        reg64(stream, REG_A6XX_SP_TP_BORDER_COLOR_BASE_ADDR, table + kTableBorderColorAt);
        reg64(stream, REG_A6XX_SP_PS_TP_BORDER_COLOR_BASE_ADDR, table + kTableBorderColorAt);
        for (const RegWrite& w : kStaticStateTail) reg(stream, w.reg, w.value);
    }
    // 2. RB_CCU_CNTL for sysmem after a WFI ("isn't pipelined", tu_cmd_buffer.cc:373-377; fd6_emit.cc:828 "early a6xx
    // needed this"): 0x10000000 in both witnesses (rbCcuCntlSysmem); bit 2, CONCURRENT_RESOLVE, is what hakios's kernel
    // wrote at boot (hakios.adreno.c:2904) and Mesa never sets for this chip -- the switch is the bisect's
    if (o.ccuCntl) {
        stream.waitForIdle();
        reg(stream, REG_A6XX_RB_CCU_CNTL, rbCcuCntlSysmem() | (o.ccuConcurrentResolve ? A6XX_RB_CCU_CNTL_CONCURRENT_RESOLVE : 0u));
    }
    // fd6's LRZ_FLUSH at the start of a sysmem pass (fd6_gmem.cc:2001); turnip has none here. Under lrzOff with the LRZ
    // registers below, since it is the LRZ it flushes
    if (o.lrzOff) {
        event(stream, LRZ_FLUSH);
    }
    // 3. pass begin (tu6_sysmem_render_begin, tu_cmd_buffer.cc:2093-2142; fd6_emit_sysmem_prep, fd6_gmem.cc:2020-2056):
    // the window scissor is the whole target (BR inclusive: tu6_emit_window_scissor :736-747), GRAS_2D_RESOLVE_CNTL_1/2
    // beside it (:745-746), the four A6XX window offsets 0 (set_window_offset, fd6_gmem.cc:1223-1235; turnip's
    // A7XX_SP_PS_2D_WINDOW_OFFSET is not copied), GRAS/RB_BIN_CONTROL with BUFFERS_IN_SYSMEM and no bins (0x00c00000 as
    // fd6 and r3d; 0x03c00000 with turnip's LRZ feedback mask under binControlLrzFeedback), RB_BIN_CONTROL2 0, the
    // RM6_DIRECT_RENDER marker, CP_SKIP_IB2_ENABLE_GLOBAL 0, CP_SET_VISIBILITY_OVERRIDE 1 (what makes a draw without a
    // visibility stream legal), CP_SET_MODE 0. VPC_SO_DISABLE stays at the static table's 1 (turnip's; fd6 writes 0
    // here, fd6_gmem.cc:2053): not switchable in render::Options, named for the lead.
    if (o.passBegin) {
        regs(stream, REG_A6XX_GRAS_SC_WINDOW_SCISSOR_TL, {regXY(0, 0), regXY(W - 1, H - 1)});
        regs(stream, REG_A6XX_GRAS_2D_RESOLVE_CNTL_1, {regXY(0, 0), regXY(W - 1, H - 1)});
        reg(stream, REG_A6XX_RB_WINDOW_OFFSET, regXY(0, 0));
        reg(stream, REG_A6XX_RB_WINDOW_OFFSET2, regXY(0, 0));
        reg(stream, REG_A6XX_SP_WINDOW_OFFSET, regXY(0, 0));
        reg(stream, REG_A6XX_SP_TP_WINDOW_OFFSET, regXY(0, 0));
        reg(stream, REG_A6XX_GRAS_BIN_CONTROL, binControlSysmem(o.binControlLrzFeedback));
        reg(stream, REG_A6XX_RB_BIN_CONTROL, binControlSysmem(o.binControlLrzFeedback));
        reg(stream, REG_A6XX_RB_BIN_CONTROL2, 0);
    }
    if (o.marker) {
        command1(stream, CP_SET_MARKER, setMarker0(RM6_DIRECT_RENDER));
    }
    if (o.passBegin) {
        command1(stream, CP_SKIP_IB2_ENABLE_GLOBAL, 0);
        command1(stream, CP_SET_VISIBILITY_OVERRIDE, 1);
        command1(stream, CP_SET_MODE, 0);
    }
}

void passTail(pm4::Stream& stream, uint64_t table, const Options& o, bool depth = false) {
    // 19. the tail: a WFI (as compute's), then what puts the colour in memory -- PC_CCU_FLUSH_COLOR_TS as a 4-word event
    // writing 1 (turnip's form, tu_cmd_buffer.cc:48-70, with a value where turnip writes a dummy) and a wait for it
    // (neither witness waits: both let the kernel's fence follow; the kernel's own fence here has no CCU flush,
    // hakios.adreno.c:3496-3516, so the wait is cheap insurance); LRZ_FLUSH as both witnesses end a pass (tu_lrz.cc:465,
    // fd6_gmem.cc:2114); RB_DONE_TS only under tailRbDone (in neither witness's render end); CACHE_FLUSH_TS writing 2 and
    // CP_WAIT_MEM_GTE for it, compute's measured tail
    stream.waitForIdle();
    crumb(stream, kTraceIdle);
    {
        const uint64_t ts = table + kTableTimestampsAt;
        if (o.tailCcuFlush) {
            eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, ts, 1, o.tailTimestampBit);
            waitForWord(stream, ts, 1);
            crumb(stream, kTraceCcu);
        }
        // with a depth attachment its CCU too (tu6_emit_flushes' FD_CCU_CLEAN_DEPTH, the 4-word PC_CCU_FLUSH_DEPTH_TS on
        // A6XX): every draw is a pass of its own here, so the next draw's depth test must find this one's depth in memory
        if (depth && o.tailDepthFlush) {
            eventTimestamp(stream, PC_CCU_FLUSH_DEPTH_TS, table + kTableDepthFlushAt, kDepthFlushValue, false);
            waitForWord(stream, table + kTableDepthFlushAt, kDepthFlushValue);
        }
        if (o.tailLrzFlush) {
            event(stream, LRZ_FLUSH);
            crumb(stream, kTraceLrz);
        }
        if (o.tailRbDone) {
            eventTimestamp(stream, RB_DONE_TS, ts + 8, 3, o.tailTimestampBit);
            waitForWord(stream, ts + 8, 3);
        }
        if (o.tailCacheFlush) {
            eventTimestamp(stream, CACHE_FLUSH_TS, ts + 4, 2, o.tailTimestampBit);
            waitForWordAtLeast(stream, ts + 4, 2);
            crumb(stream, kTraceCache);
        }
    }
}

}  // namespace

namespace {
// What a draw's state costs the processor (UI-PERF-PLAN.md task 19): of some 35 us a draw on the phone, 8 went to making
// the stream's words, and most of them come out the same for every draw of a pipeline. The words of the steps that the
// two stages and which attachments the pass has decide alone (12 to 14: the VPC link, the FS's inputs and outputs, ~100
// words) are kept by the Program (ProgramMemo, render.hpp) and copied in, with the stages' link, made once;
// the steps the pass decides (4 to 8: depth, the colour targets, MSAA, RB_RENDER_CNTL, LRZ) are kept for the last pass
// seen. The words are the same words, so what the GPU is given does not change (a730_test: a730_state_memo_writes_the_same_words).
bool gStateMemo = true;

// steps 4-8's inputs, word by word, and the words they made, for the last pass seen
struct PassMemo {
    std::vector<uint32_t> key, words;
};
thread_local PassMemo tPass;

// Draw-state groups (StateGroups, DRAW-STATE-PLAN.md A1, A2, A3): setDrawState's mode, turnip's IDs for the groups,
// and streams used for building blocks before they go to GPU memory.
uint32_t gDrawState = 0;
enum GroupSlot : uint32_t { kSlotConfig, kSlotVs, kSlotVpc, kSlotFs, kSlotBlend, kSlotVertexInput };
static_assert(ProgramMemo::kPipelineGroups == 6, "a slot for each pipeline group");
constexpr uint32_t kGroupId[ProgramMemo::kPipelineGroups] = {0, 1, 7, 8, 28, 29};
constexpr uint32_t kAllModes = CP_SET_DRAW_STATE__0_BINNING | CP_SET_DRAW_STATE__0_GMEM | CP_SET_DRAW_STATE__0_SYSMEM;
constexpr uint32_t kGroupModes[ProgramMemo::kPipelineGroups] = {kAllModes, kAllModes, kAllModes, kAllModes, kAllModes, kAllModes};
constexpr bool kGroupAlwaysDirty[ProgramMemo::kPipelineGroups] = {false, true, false, true, false, false};
constexpr uint32_t kDrawGroupId = 9;
thread_local pm4::Stream tPipe[ProgramMemo::kPipelineGroups], tDrawGroup;
thread_local std::vector<uint32_t> tPipeKey;

constexpr uint32_t kAllGroupIds[PassDrawState::kNumGroups] = {0, 1, 7, 8, 10, 11, 12, 13, 14, 15, 20, 21, 22, 28, 29};
enum AllGroupIdx : uint32_t {
    gCfg = 0, gVs = 1, gVpc = 2, gFs = 3,
    gVb = 4, gConsts = 5, gFsTex = 6, gVsTex = 7, gIbo = 8, gVsParams = 9,
    gRast = 10, gViewport = 11, gZsa = 12,
    gBlend = 13, gVi = 14
};
constexpr uint32_t kPipeToAllIdx[ProgramMemo::kPipelineGroups] = {gCfg, gVs, gVpc, gFs, gBlend, gVi};
constexpr bool kIsHlsqGroup[PassDrawState::kNumGroups] = {
    false, true, false, true,   // 0, 1, 7, 8
    false, true, true, true, true, true,   // 10, 11, 12, 13, 14, 15
    false, false, false, false, false   // 20, 21, 22, 28, 29
};

const ProgramMemo::StaticInfo& staticInfoOf(const Program& program) {
    auto matches = [&](const ProgramMemo::StaticInfo& si) {
        return si.rawVsIbos == program.vs.k.numIbos && si.rawFsIbos == program.fs.k.numIbos &&
               si.rawVsSamp == program.vs.k.numSamp && si.rawFsSamp == program.fs.k.numSamp &&
               si.rawVsWords == program.vs.k.words && si.rawFsWords == program.fs.k.words;
    };
    if (program.memo->staticReady.load(std::memory_order_acquire) && matches(program.memo->staticInfo)) {
        return program.memo->staticInfo;
    }
    std::lock_guard<std::mutex> g(program.memo->lock);
    if (!program.memo->staticReady.load(std::memory_order_relaxed) || !matches(program.memo->staticInfo)) {
        ProgramMemo::StaticInfo info{};
        const Stage& vs = program.vs;
        const Stage& fs = program.fs;
        std::string dummyWhy;
        bool valid = (vs.kind == kStageVertex && fs.kind == kStageFragment &&
                      checkStage(vs, &dummyWhy) && checkStage(fs, &dummyWhy) &&
                      vs.k.constlen + fs.k.constlen <= kMaxConstPipeline &&
                      vs.clipMask == 0 && vs.cullMask == 0 && !vs.writesLayer && !vs.writesViewport &&
                      fs.numColorOutputs <= kMaxColorOutputs &&
                      fs.stencilRefRegid == kRegidNone && !fs.writesStencilref &&
                      fs.sampleMaskRegid == kRegidNone && !fs.writesSmask &&
                      fs.sampleIdRegid == kRegidNone && fs.sampleMaskInRegid == kRegidNone &&
                      !validReg(fs.ijRegid[IJ_PERSP_SAMPLE]) && !validReg(fs.ijRegid[IJ_PERSP_CENTROID]) &&
                      !validReg(fs.ijRegid[IJ_LINEAR_SAMPLE]) && !validReg(fs.ijRegid[IJ_LINEAR_CENTROID]) &&
                      !fs.perSamp && !fs.readsPrimid);
        for (uint32_t t = 0; t < vs.k.numTextureSlots && t < kMaxTextureSlots; t++) {
            if (vs.k.textures[t].kind == kTexSampled) info.vsNumTex = t + 1;
            else if (vs.k.textures[t].kind == kTexImage) info.hasImage = true;
        }
        for (uint32_t t = 0; t < fs.k.numTextureSlots && t < kMaxTextureSlots; t++) {
            if (fs.k.textures[t].kind == kTexSampled) {
                info.fsNumTex = t + 1;
                if (fs.k.textures[t].fbTarget != 0) info.fbReadMask |= 1u << (fs.k.textures[t].fbTarget - 1u);
            } else if (fs.k.textures[t].kind == kTexImage) {
                info.hasImage = true;
            }
        }
        if (info.vsNumTex != 0) {
            info.vsNumSamp = 1;
            for (uint32_t m = 0; m < kMaxTextureSlots; m++) {
                if ((vs.k.samplerMask >> m) & 1) info.vsNumSamp = m + 1;
            }
        }
        if (info.fsNumTex != 0) {
            info.fsNumSamp = 1;
            for (uint32_t m = 0; m < kMaxTextureSlots; m++) {
                if ((fs.k.samplerMask >> m) & 1) info.fsNumSamp = m + 1;
            }
        } else if (fs.numSamplerPrefetch != 0) {
            valid = false;
        }
        if (fs.numSamplerPrefetch > kMaxSamplerPrefetch) {
            valid = false;
        } else {
            for (uint32_t i = 0; i < fs.numSamplerPrefetch; i++) {
                const SamplerPrefetch& pf = fs.prefetch[i];
                if (pf.bindless != 0 || pf.cmd != TEX_PREFETCH_SAM ||
                    pf.texId >= info.fsNumTex || fs.k.textures[pf.texId].kind != kTexSampled ||
                    ((fs.k.samplerMask >> pf.sampId) & 1) == 0) {
                    valid = false;
                }
            }
        }
        info.vsIboCount = gfxIboCount(vs.k);
        info.fsIboCount = gfxIboCount(fs.k);
        info.hasVsPvtMem = vs.k.pvtmemSize != 0;
        info.hasFsPvtMem = fs.k.pvtmemSize != 0;
        for (uint32_t i = 0; i < vs.numInputs && i < kMaxStageInputs; i++) {
            const StageInput& in = vs.inputs[i];
            if (in.sysval || in.regid == kRegidNone) continue;
            if (in.slot < kVertAttribGeneric0 || in.slot - kVertAttribGeneric0 >= kMaxVertexAttributes ||
                info.vsAttrCount >= kMaxVertexAttributes) {
                valid = false;
                break;
            }
            info.vsAttrs[info.vsAttrCount++] = ProgramMemo::StaticInfo::AttrMeta{
                uint8_t(in.slot - kVertAttribGeneric0), in.compmask, in.regid};
        }
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            if (fs.colorRegid[i] != kRegidNone) info.fsColorMask |= 1u << i;
            info.fsColorClass[i] = kElemFloat;
        }
        for (uint32_t k = 0; k < fs.numOutputs && k < kMaxStageOutputs; k++) {
            if (fs.outputs[k].slot >= kFragResultData0 && fs.outputs[k].slot < kFragResultData0 + kMaxColorOutputs) {
                info.fsColorClass[fs.outputs[k].slot - kFragResultData0] = fs.outputs[k].pad;
            }
        }
        info.stagesValid = valid;
        info.rawVsIbos = program.vs.k.numIbos;
        info.rawFsIbos = program.fs.k.numIbos;
        info.rawVsSamp = program.vs.k.numSamp;
        info.rawFsSamp = program.fs.k.numSamp;
        info.rawVsWords = program.vs.k.words;
        info.rawFsWords = program.fs.k.words;
        program.memo->staticInfo = info;
        program.memo->staticReady.store(true, std::memory_order_release);
    }
    return program.memo->staticInfo;
}

void emitPassStateSteps(pm4::Stream& stream, const RenderPass& pass, const MrtWords mrts[kMaxColorOutputs],
                        uint32_t numRt, uint32_t samples, uint32_t srgbMask, bool g7, const GmemPlan* gmem, const Options& o) {
    if (o.zsNone && pass.depth == nullptr) {
        regs(stream, REG_A6XX_RB_DEPTH_BUFFER_INFO, {A6XX_RB_DEPTH_BUFFER_INFO_DEPTH_FORMAT(DEPTH6_NONE), 0, 0, 0, 0, 0});
        reg(stream, REG_A6XX_GRAS_SU_DEPTH_BUFFER_INFO, A6XX_GRAS_SU_DEPTH_BUFFER_INFO_DEPTH_FORMAT(DEPTH6_NONE));
        reg(stream, REG_A6XX_RB_STENCIL_INFO, 0);
    }
    if (pass.depth != nullptr) {
        const Texture& d = *pass.depth;
        const uint64_t depthAt = d.levelAddress(pass.depthLevel) + uint64_t(pass.depthSlice) * d.sliceBytes();
        const a6xx_depth_format depthFormat = d.format() == PixelFormat::kDepth16Unorm ? DEPTH6_16 : DEPTH6_32;
        regs(stream, REG_A6XX_RB_DEPTH_BUFFER_INFO,
             {A6XX_RB_DEPTH_BUFFER_INFO_DEPTH_FORMAT(depthFormat) | (g7 ? gen7::A7XX_RB_DEPTH_BUFFER_INFO_TILEMODE(TILE6_3) : 0u),
              A6XX_RB_DEPTH_BUFFER_PITCH(uint32_t(d.level(pass.depthLevel).pitch)),
              A6XX_RB_DEPTH_BUFFER_ARRAY_PITCH(uint32_t(d.depthPlaneBytes())), uint32_t(depthAt), uint32_t(depthAt >> 32), 0});
        reg(stream, REG_A6XX_GRAS_SU_DEPTH_BUFFER_INFO, A6XX_GRAS_SU_DEPTH_BUFFER_INFO_DEPTH_FORMAT(depthFormat));
        regs(stream, REG_A6XX_RB_DEPTH_FLAG_BUFFER_BASE, {0, 0, 0});
        if (pass.stencil != nullptr) {
            const uint64_t sb = d.gpuAddress() + d.stencilOffset(pass.depthLevel);
            regs(stream, REG_A6XX_RB_STENCIL_INFO,
                 {A6XX_RB_STENCIL_INFO_SEPARATE_STENCIL | (g7 ? gen7::A7XX_RB_STENCIL_INFO_TILEMODE(TILE6_3) : 0u),
                  uint32_t(d.stencilPitch(pass.depthLevel) >> 6), uint32_t(d.stencilPlaneBytes(pass.depthLevel) >> 6), uint32_t(sb), uint32_t(sb >> 32), 0});
        } else {
            reg(stream, REG_A6XX_RB_STENCIL_INFO, 0);
        }
    }
    if (o.mrt) {
        for (uint32_t i = 0; i < numRt; i++) {
            const MrtWords& m = mrts[i];
            const uint32_t bufInfo = m.bufInfo | (g7 && m.flagPitch != 0 ? 0x800u : 0u);
            regs(stream, regRbMrt(REG_A6XX_RB_MRT_BUF_INFO, i), {bufInfo, m.pitch, m.arrayPitch, m.baseLo, m.baseHi, m.baseGmem});
            reg(stream, regSpFsMrtReg(i), m.spFsMrtReg);
            regs(stream, regRbMrtFlagBuffer(REG_A6XX_RB_MRT_FLAG_BUFFER_ADDR, i), {m.flagLo, m.flagHi, m.flagPitch});
        }
        reg(stream, REG_A6XX_GRAS_LRZ_MRT_BUF_INFO_0, A6XX_GRAS_LRZ_MRT_BUF_INFO_0_COLOR_FORMAT(mrtFormatOf(mrts[0].bufInfo)));
        reg(stream, REG_A6XX_RB_DITHER_CNTL, 0);
        reg(stream, REG_A6XX_RB_SRGB_CNTL, srgbMask);
        reg(stream, REG_A6XX_SP_SRGB_CNTL, srgbMask);
        reg(stream, REG_A6XX_GRAS_MAX_LAYER_INDEX, 0);
    }
    if (o.msaaOff) {
        const a3xx_msaa_samples m = samples == 4 ? MSAA_FOUR : samples == 2 ? MSAA_TWO : MSAA_ONE;
        regs(stream, REG_A6XX_SP_TP_RAS_MSAA_CNTL,
             {A6XX_SP_TP_RAS_MSAA_CNTL_SAMPLES(m),
              m == MSAA_ONE ? A6XX_SP_TP_DEST_MSAA_CNTL_MSAA_DISABLE : A6XX_SP_TP_DEST_MSAA_CNTL_SAMPLES(m)});
        reg(stream, REG_A6XX_SP_TP_SAMPLE_CONFIG, 0);
        regs(stream, REG_A6XX_GRAS_RAS_MSAA_CNTL,
             {A6XX_GRAS_RAS_MSAA_CNTL_SAMPLES(m),
              m == MSAA_ONE ? A6XX_GRAS_DEST_MSAA_CNTL_MSAA_DISABLE : A6XX_GRAS_DEST_MSAA_CNTL_SAMPLES(m), 0});
        regs(stream, REG_A6XX_RB_RAS_MSAA_CNTL,
             {A6XX_RB_RAS_MSAA_CNTL_SAMPLES(m),
              m == MSAA_ONE ? A6XX_RB_DEST_MSAA_CNTL_MSAA_DISABLE : A6XX_RB_DEST_MSAA_CNTL_SAMPLES(m), 0});
        reg(stream, REG_A6XX_RB_BLIT_GMEM_MSAA_CNTL, 0);
    }
    if (o.renderCntl && g7 && gmem == nullptr) {
        reg(stream, REG_A6XX_RB_RENDER_CNTL, 0);
        gen7::raw(stream, 0x8116, 0);
    }
    if (o.renderCntl && !g7) {
        uint32_t flagMrts = 0;
        for (uint32_t i = 0; i < numRt; i++) flagMrts |= mrts[i].flagPitch != 0 ? 1u << i : 0u;
        reg(stream, REG_A6XX_RB_RENDER_CNTL, o.renderCntlZero ? 0u : rbRenderCntlSysmem() | A6XX_RB_RENDER_CNTL_FLAG_MRTS(flagMrts));
    }
    if (o.lrzOff) {
        reg(stream, REG_A6XX_GRAS_LRZ_CNTL, 0);
        reg(stream, REG_A6XX_RB_LRZ_CNTL, 0);
        regs(stream, REG_A6XX_GRAS_LRZ_BUFFER_BASE, {0, 0, 0, 0, 0});
        if (g7) {
            gen7::raw(stream, 0x810b, 0);
            gen7::raw(stream, 0x8113, 0);
        }
    }
}

void emitVpcAndFsSteps(pm4::Stream& sVpc, pm4::Stream& sFs, const Stage& fs, const Linkage& link,
                       uint8_t activeColorMask, uint32_t numRt, uint32_t numOut, bool hasDepth, bool dual, bool g7, const Options& o) {
    if (o.vpc) {
        for (uint32_t i = 0; i < (link.cnt + 1) / 2; i++) {
            const Linkage::Var& a = link.var[2 * i];
            const bool hasB = 2 * i + 1 < link.cnt;
            const Linkage::Var& b = link.var[hasB ? 2 * i + 1 : 2 * i];
            reg(sVpc, regSpVsOutReg(i), spVsOutReg(a.regid, a.compmask, hasB ? b.regid : 0u, hasB ? b.compmask : 0u));
        }
        for (uint32_t i = 0; i < (link.cnt + 3) / 4; i++) {
            uint32_t loc[4] = {0, 0, 0, 0};
            for (uint32_t j = 0; j < 4 && 4 * i + j < link.cnt; j++) loc[j] = link.var[4 * i + j].loc;
            reg(sVpc, regSpVsVpcDstReg(i), spVsVpcDstReg(loc[0], loc[1], loc[2], loc[3]));
        }
        reg(sVpc, REG_A6XX_VPC_VS_PACK, vpcVsPack(link.maxLoc, link.positionLoc, link.psizeLoc));
        reg(sVpc, REG_A6XX_VPC_VS_CLIP_CNTL, vpcVsClipCntl(0));
        reg(sVpc, REG_A6XX_VPC_VS_CLIP_CNTL_V2, vpcVsClipCntl(0));
        reg(sVpc, REG_A6XX_GRAS_VS_CL_CNTL, grasVsClCntl(0, 0));
        reg(sVpc, REG_A6XX_PC_VS_OUT_CNTL, pcVsOutCntl(link.maxLoc, link.psizeLoc != kLocNone));
        reg(sVpc, REG_A6XX_SP_VS_PRIMITIVE_CNTL, spVsPrimitiveCntl(link.cnt));
        reg(sVpc, REG_A6XX_VPC_VS_LAYER_CNTL, vpcVsLayerCntl());
        reg(sVpc, REG_A6XX_VPC_VS_LAYER_CNTL_V2, vpcVsLayerCntl());
        reg(sVpc, REG_A6XX_GRAS_VS_LAYER_CNTL, 0);
        sVpc.registers(regVpcVaryingInterpMode(0), link.interpMode, kVpcVaryingRegs);
        sVpc.registers(regVpcVaryingPsReplMode(0), link.psReplMode, kVpcVaryingRegs);
        reg(sVpc, REG_A6XX_PC_PS_CNTL, 0);
        if (g7) {
            gen7::raw(sVpc, 0x8110, 0x2);
            gen7::raw(sVpc, 0xa9aa, 0);
        }
        reg(sVpc, REG_A6XX_VPC_SO_CNTL, 0);
        reg(sVpc, REG_A6XX_VPC_SO_STREAM_CNTL, 0);
        reg(sVpc, REG_A6XX_PC_SO_STREAM_CNTL, 0);
    }
    const a6xx_threadsize fsThreads = fs.k.doubleThreadsize ? THREAD128 : THREAD64;
    const uint32_t* ij = fs.ijRegid;
    const bool needSize = validReg(fs.faceRegid) || fs.fragcoordCompmask != 0;
    const uint32_t ijbits = ijBits(ij, needSize, false);
    if (o.fsInputs) {
        {
            uint32_t w[1 + kMaxSamplerPrefetch];
            w[0] = spFsPrefetchCntl(fs.numSamplerPrefetch, !validReg(ij[IJ_PERSP_PIXEL]), fs.prefetchEndOfQuad != 0);
            if (g7) w[0] |= 0x1ffu << 6 | 0x1ffu << 16;
            for (uint32_t i = 0; i < fs.numSamplerPrefetch; i++) {
                const SamplerPrefetch& pf = fs.prefetch[i];
                w[1 + i] = g7 ? gen7::spFsPrefetchCmd(pf.src, pf.dst, pf.wrmask, pf.half != 0, pf.cmd)
                              : spFsPrefetchCmd(pf.src, pf.sampId, pf.texId, pf.dst, pf.wrmask, pf.half != 0, pf.cmd);
            }
            sFs.registers(REG_A6XX_SP_FS_PREFETCH_CNTL, w, 1 + fs.numSamplerPrefetch);
            for (uint32_t i = 0; g7 && i < fs.numSamplerPrefetch; i++) {
                gen7::raw(sFs, gen7::REG_A6XX_SP_FS_BINDLESS_PREFETCH_CMD + i, gen7::spFsBindlessPrefetchCmd(fs.prefetch[i].sampId, fs.prefetch[i].texId));
            }
        }
        regs(sFs, REG_A6XX_HLSQ_CONTROL_1_REG,
             {hlsqControl1Reg(), hlsqControl2Reg(fs.faceRegid, fs.sampleIdRegid, fs.sampleMaskInRegid, ij[IJ_PERSP_CENTER_RHW]),
              hlsqControl3Reg(ij[IJ_PERSP_PIXEL], ij[IJ_LINEAR_PIXEL], ij[IJ_PERSP_CENTROID], ij[IJ_LINEAR_CENTROID]),
              hlsqControl4Reg(ij[IJ_PERSP_SAMPLE], ij[IJ_LINEAR_SAMPLE], fs.fragCoordRegid, validReg(fs.fragCoordRegid) ? fs.fragCoordRegid + 2 : kRegidNone),
              hlsqControl5Reg()});
        if (g7) {
            uint32_t sysvalRegs = 0;
            for (uint32_t i = 0; i < kIjCount; i++) {
                if (validReg(ij[i])) sysvalRegs += i == IJ_PERSP_CENTER_RHW ? 1 : 2;
            }
            for (uint32_t r : {fs.faceRegid, fs.sampleIdRegid, fs.sampleMaskInRegid}) sysvalRegs += validReg(r) ? 1 : 0;
            sysvalRegs += validReg(fs.fragCoordRegid) ? 4 : 0;
            gen7::raw(sFs, 0xa9ae, sysvalRegs | 0x300u);
        }
        reg(sFs, REG_A6XX_HLSQ_FS_CNTL_0, hlsqFsCntl0(fsThreads, fs.totalIn != 0));
        reg(sFs, REG_A6XX_GRAS_CNTL, grasCntl(ijbits, fs.fragcoordCompmask));
        regs(sFs, REG_A6XX_RB_RENDER_CONTROL0,
             {rbRenderControl0(ijbits, fs.fragcoordCompmask, fs.totalIn != 0),
              rbRenderControl1(validReg(fs.faceRegid), validReg(fs.sampleIdRegid), validReg(fs.sampleMaskInRegid), validReg(ij[IJ_PERSP_CENTER_RHW]))});
        reg(sFs, REG_A6XX_RB_SAMPLE_CNTL, 0);
        reg(sFs, REG_A6XX_GRAS_LRZ_PS_INPUT_CNTL, 0);
        reg(sFs, REG_A6XX_GRAS_SAMPLE_CNTL, 0);
        uint32_t disable[kVpcVarDisableRegs];
        for (uint32_t i = 0; i < kVpcVarDisableRegs; i++) disable[i] = vpcVarDisable(link.varmask[i]);
        sFs.registers(regVpcVarDisable(0), disable, kVpcVarDisableRegs);
        reg(sFs, REG_A6XX_VPC_CNTL_0, vpcCntl0(fs.totalIn, kLocNone, fs.totalIn != 0, kLocNone));
    }
    if (o.fsOutputs) {
        uint32_t components = link.mrtComponents;
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            if (((activeColorMask >> i) & 1) == 0) components &= ~(0xfu << (4 * i));
        }
        const bool fragDepth = fs.depthRegid != kRegidNone && hasDepth;
        uint32_t out[3 + kMaxColorOutputs];
        uint32_t outCount = 0;
        out[outCount++] = components;
        out[outCount++] = spFsOutputCntl0(fragDepth ? fs.depthRegid : kRegidNone, kRegidNone, kRegidNone, dual);
        out[outCount++] = A6XX_SP_FS_OUTPUT_CNTL1_MRT(numRt);
        for (uint32_t i = 0; i < numOut; i++) {
            const uint32_t regid = ((activeColorMask >> i) & 1) ? fs.colorRegid[i] : kRegidNone;
            out[outCount++] = spFsOutputReg(regid, fs.colorHalf[i] != 0);
        }
        sFs.registers(REG_A6XX_SP_FS_RENDER_COMPONENTS, out, outCount);
        regs(sFs, REG_A6XX_RB_FS_OUTPUT_CNTL0,
             {(fragDepth ? A6XX_RB_FS_OUTPUT_CNTL0_FRAG_WRITES_Z : 0u) | (dual ? A6XX_RB_FS_OUTPUT_CNTL0_DUAL_COLOR_IN_ENABLE : 0u),
              A6XX_RB_FS_OUTPUT_CNTL1_MRT(numRt), components});
        if (g7) {
            const uint32_t none[2] = {0, 0};
            sFs.registers(0xaa02, none, 2);
        }
    }
}

void emitRastGroupRegs(pm4::Stream& st, const Draw& draw, bool g7, bool ordered, bool orderedSysmem) {
    reg(st, REG_A6XX_GRAS_CL_CNTL, grasClCntl(true, true, false, false, g7));
    reg(st, REG_A6XX_GRAS_SU_CNTL, grasSuCntl(draw.cullMode == 1, draw.cullMode == 2, draw.winding == 0));
    reg(st, REG_A6XX_VPC_POLYGON_MODE, A6XX_VPC_POLYGON_MODE_MODE(POLYMODE6_TRIANGLES));
    reg(st, REG_A6XX_PC_POLYGON_MODE, A6XX_PC_POLYGON_MODE_MODE(POLYMODE6_TRIANGLES));
    if (g7) gen7::raw(st, 0x9307, A6XX_VPC_POLYGON_MODE_MODE(POLYMODE6_TRIANGLES));
    reg(st, REG_A6XX_PC_RASTER_CNTL, 0);
    if (!g7) reg(st, REG_A6XX_VPC_UNKNOWN_9107, 0);
    regs(st, REG_A6XX_GRAS_SU_POINT_MINMAX, {grasSuPointMinmax(1, 0xffc0), grasSuPointSize(16)});
    regs(st, REG_A6XX_GRAS_SU_POLY_OFFSET_SCALE, {0, 0, 0});
    if (!g7) {
        reg(st, REG_A6XX_RB_UNKNOWN_8A00, 0);
        reg(st, REG_A6XX_RB_UNKNOWN_8A10, 0);
        reg(st, REG_A6XX_RB_UNKNOWN_8A20, 0);
        reg(st, REG_A6XX_RB_UNKNOWN_8A30, 0);
    }
    reg(st, REG_A6XX_GRAS_SC_CNTL,
        ordered         ? A6XX_GRAS_SC_CNTL_CCUSINGLECACHELINESIZE(2) | A6XX_GRAS_SC_CNTL_SINGLE_PRIM_MODE(FLUSH_PER_OVERLAP)
        : orderedSysmem ? A6XX_GRAS_SC_CNTL_CCUSINGLECACHELINESIZE(2) | A6XX_GRAS_SC_CNTL_SINGLE_PRIM_MODE(FLUSH_PER_OVERLAP_AND_OVERWRITE)
                        : grasScCntlSysmem());
}

void emitViewportGroupRegs(pm4::Stream& st, const Viewport& vp, const Scissor& sc, uint32_t W, uint32_t H) {
    const ViewportWords v = viewportWords(vp.x, vp.y, vp.width, vp.height, vp.znear, vp.zfar);
    regs(st, regGrasClVport(REG_A6XX_GRAS_CL_VPORT_XOFFSET, 0), {v.xoffset, v.xscale, v.yoffset, v.yscale, v.zoffset, v.zscale});
    const uint32_t vx0 = uint32_t(std::max(0.0, std::floor(vp.x))), vy0 = uint32_t(std::max(0.0, std::floor(vp.y)));
    const uint32_t vx1 = std::min(W, uint32_t(std::ceil(vp.x + vp.width))) - 1, vy1 = std::min(H, uint32_t(std::ceil(vp.y + vp.height))) - 1;
    regs(st, regGrasScViewportScissor(REG_A6XX_GRAS_SC_VIEWPORT_SCISSOR_TL, 0), {scissorXY(vx0, vy0), scissorXY(vx1, vy1)});
    const float zmin = float(std::min(vp.znear, vp.zfar)), zmax = float(std::max(vp.znear, vp.zfar));
    regs(st, regGrasClZClamp(REG_A6XX_GRAS_CL_Z_CLAMP_MIN, 0), {fui(zmin), fui(zmax)});
    reg(st, REG_A6XX_GRAS_CL_GUARDBAND_CLIP_ADJ, guardbandClipAdj(vp.x + vp.width / 2, vp.width / 2, vp.y + vp.height / 2, -vp.height / 2));
    regs(st, REG_A6XX_RB_Z_CLAMP_MIN, {fui(zmin), fui(zmax)});
    regs(st, regGrasScScreenScissor(REG_A6XX_GRAS_SC_SCREEN_SCISSOR_TL, 0), {scissorXY(sc.x, sc.y), scissorXY(sc.x + sc.width - 1, sc.y + sc.height - 1)});
}

void emitZsaGroupRegs(pm4::Stream& st, const Draw& draw, const RenderPass& pass, const Stage& fs, bool depthTest, bool g7) {
    const StencilState& dSt = draw.stencil;
    regs(st, REG_A6XX_RB_BLEND_RED_F32, {fui(draw.blendColor[0]), fui(draw.blendColor[1]), fui(draw.blendColor[2]), fui(draw.blendColor[3]), 0});
    const bool stencilWrites = dSt.enabled && (dSt.front.writeMask != 0 || dSt.back.writeMask != 0);
    const a6xx_ztest_mode zmode = pass.depth == nullptr ? (g7 ? A6XX_LATE_Z : A6XX_EARLY_Z)
                                  : (!depthTest && !dSt.enabled) || (fs.hasKill && (draw.depth.write || stencilWrites)) || fs.depthRegid != kRegidNone
                                      ? A6XX_LATE_Z
                                      : A6XX_EARLY_Z;
    const uint32_t depthCntl = pass.depth == nullptr ? 0u
                               : (depthTest ? A6XX_RB_DEPTH_CNTL_Z_TEST_ENABLE | A6XX_RB_DEPTH_CNTL_Z_READ_ENABLE : 0u) |
                                     (depthTest && draw.depth.write ? A6XX_RB_DEPTH_CNTL_Z_WRITE_ENABLE : 0u) |
                                     A6XX_RB_DEPTH_CNTL_ZFUNC(adreno_compare_func(draw.depth.compare));
    regs(st, REG_A6XX_RB_DEPTH_PLANE_CNTL,
         {A6XX_RB_DEPTH_PLANE_CNTL_Z_MODE(zmode), depthCntl | (g7 ? A6XX_RB_DEPTH_CNTL_Z_CLAMP_ENABLE : 0u)});
    regs(st, REG_A6XX_GRAS_SU_DEPTH_CNTL,
         {depthTest && pass.depth != nullptr ? A6XX_GRAS_SU_DEPTH_CNTL_Z_TEST_ENABLE : 0u,
          dSt.enabled ? A6XX_GRAS_SU_STENCIL_CNTL_STENCIL_ENABLE : 0u});
    reg(st, REG_A6XX_GRAS_SU_DEPTH_PLANE_CNTL, A6XX_GRAS_SU_DEPTH_PLANE_CNTL_Z_MODE(zmode));
    if (dSt.enabled) {
        const StencilFace &f = dSt.front, &bk = dSt.back;
        reg(st, REG_A6XX_RB_STENCIL_CONTROL,
            A6XX_RB_STENCIL_CONTROL_STENCIL_ENABLE | A6XX_RB_STENCIL_CONTROL_STENCIL_ENABLE_BF | A6XX_RB_STENCIL_CONTROL_STENCIL_READ |
                A6XX_RB_STENCIL_CONTROL_FUNC(adreno_compare_func(f.compare)) | A6XX_RB_STENCIL_CONTROL_FAIL(adreno_stencil_op(f.stencilFail)) |
                A6XX_RB_STENCIL_CONTROL_ZPASS(adreno_stencil_op(f.pass)) | A6XX_RB_STENCIL_CONTROL_ZFAIL(adreno_stencil_op(f.depthFail)) |
                A6XX_RB_STENCIL_CONTROL_FUNC_BF(adreno_compare_func(bk.compare)) | A6XX_RB_STENCIL_CONTROL_FAIL_BF(adreno_stencil_op(bk.stencilFail)) |
                A6XX_RB_STENCIL_CONTROL_ZPASS_BF(adreno_stencil_op(bk.pass)) | A6XX_RB_STENCIL_CONTROL_ZFAIL_BF(adreno_stencil_op(bk.depthFail)));
        regs(st, REG_A6XX_RB_STENCILREF, {(dSt.frontReference & 0xffu) | (dSt.backReference & 0xffu) << 8,
                                          (f.readMask & 0xffu) | (bk.readMask & 0xffu) << 8,
                                          (f.writeMask & 0xffu) | (bk.writeMask & 0xffu) << 8});
    } else {
        reg(st, REG_A6XX_RB_STENCIL_CONTROL, 0);
        regs(st, REG_A6XX_RB_STENCILREF, {0, 0, 0});
    }
    regs(st, REG_A6XX_RB_Z_BOUNDS_MIN, {fui(0.0f), fui(1.0f)});
}

bool sameViewportKey(const PassDrawState::ViewportKey& a, const PassDrawState::ViewportKey& b) {
    return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height &&
           a.znear == b.znear && a.zfar == b.zfar &&
           a.scX == b.scX && a.scY == b.scY && a.scW == b.scW && a.scH == b.scH &&
           a.winW == b.winW && a.winH == b.winH;
}

bool sameStencilFace(const StencilFace& a, const StencilFace& b) {
    return a.compare == b.compare && a.stencilFail == b.stencilFail && a.depthFail == b.depthFail &&
           a.pass == b.pass && a.readMask == b.readMask && a.writeMask == b.writeMask;
}

bool sameZsaKey(const PassDrawState::ZsaKey& a, const PassDrawState::ZsaKey& b) {
    if (a.blendColor[0] != b.blendColor[0] || a.blendColor[1] != b.blendColor[1] ||
        a.blendColor[2] != b.blendColor[2] || a.blendColor[3] != b.blendColor[3] ||
        a.depthCompare != b.depthCompare || a.depthWrite != b.depthWrite ||
        a.hasDepth != b.hasDepth || a.g7 != b.g7 || a.fsKillOrDepth != b.fsKillOrDepth ||
        a.stencil.enabled != b.stencil.enabled) {
        return false;
    }
    if (!a.stencil.enabled) return true;
    return a.stencil.frontReference == b.stencil.frontReference &&
           a.stencil.backReference == b.stencil.backReference &&
           sameStencilFace(a.stencil.front, b.stencil.front) &&
           sameStencilFace(a.stencil.back, b.stencil.back);
}

bool allocGroupStream(StateGroups* groups, const pm4::Stream& s, uint64_t* outAddr, uint32_t* outCount, std::string* why) {
    const uint32_t nWords = uint32_t(s.size());
    if (nWords == 0) {
        *outAddr = 0;
        *outCount = 0;
        return true;
    }
    uint8_t* cpu = nullptr;
    if (!groups->alloc(4u * nWords, 64, outAddr, &cpu, why)) return false;
    std::memcpy(cpu, s.words().data(), 4ull * nWords);
    *outCount = nWords;
    return true;
}

bool emitStageTexGroup(const Stage& stage, uint32_t numTex, uint32_t numSamp, const Bindings& b, const RenderPass& pass,
                       const GmemPlan* gmem, PassDrawState::TexCache& cache, StateGroups& groups, bool isFs,
                       uint64_t* outAddr, uint32_t* outCount, std::string* why) {
    const Kernel& k = stage.k;
    auto name = [&]() { return std::string(stageName(stage)); };
    uint32_t sampPresentMask = 0;
    bool hit = cache.valid && cache.kernel == &k && cache.numTex == numTex && cache.numSamp == numSamp &&
               cache.nullMask == b.nullMask && cache.gmem == (gmem != nullptr) &&
               (gmem == nullptr || cache.gmemBinW == gmem->binW);
    if (hit) {
        for (uint32_t t = 0; t < numTex; t++) {
            const KernelTexture& kt = k.textures[t];
            if (kt.kind != kTexSampled) continue;
            if (kt.fbTarget != 0) {
                const Attachment a = attachmentOf(pass, kt.fbTarget - 1u);
                if (a.texture == nullptr) {
                    return refuse(why, name() + " reads [[color(" + n(kt.fbTarget - 1u) + ")]] through framebuffer fetch and the pass has no colour attachment " +
                                           n(kt.fbTarget - 1u));
                }
                if (a.slice != 0) {
                    return refuse(why, name() + " reads [[color(" + n(kt.fbTarget - 1u) + ")]] through framebuffer fetch from slice " + n(a.slice) +
                                           ": a fetch from a layer, face or plane past the first is not served");
                }
                if (cache.textures[t] != a.texture) { hit = false; break; }
            } else {
                const Texture* tex = t < b.textures.size() ? b.textures[t] : nullptr;
                if (tex == nullptr) {
                    return refuse(why, name() + ": no texture bound at index " + n(t));
                }
                if (cache.textures[t] != tex) { hit = false; break; }
            }
        }
    }
    if (hit) {
        for (uint32_t m = 0; m < numSamp; m++) {
            if (((k.samplerMask >> m) & 1) == 0) continue;
            const Sampler* sm = m < b.samplers.size() ? b.samplers[m] : nullptr;
            if (sm != nullptr) {
                sampPresentMask |= 1u << m;
                if (((cache.sampPresentMask >> m) & 1) == 0 ||
                    std::memcmp(cache.sampWords[m], sm->words, 16) != 0) {
                    hit = false;
                    break;
                }
            } else if ((cache.sampPresentMask >> m) & 1) {
                hit = false;
                break;
            }
        }
    }
    if (hit && cache.sampPresentMask == sampPresentMask) {
        *outAddr = cache.addr;
        *outCount = cache.words;
        return true;
    }

    // Cache miss: validate and write only numTex * 64 + numSamp * 16 bytes directly via drawAlloc.
    const uint32_t texBytes = numTex * 64;
    const uint32_t sampBytes = numSamp * 16;
    uint64_t texGpu = 0, sampGpu = 0;
    uint8_t* texCpu = nullptr;
    if (!groups.alloc(texBytes + sampBytes, 64, &texGpu, &texCpu, why)) return false;
    sampGpu = texGpu + texBytes;
    uint8_t* sampCpu = texCpu + texBytes;

    for (uint32_t t = 0; t < numTex; t++) {
        const KernelTexture& kt = k.textures[t];
        if (kt.kind != kTexSampled) {
            std::memset(texCpu + t * 64, 0, 64);
            cache.textures[t] = nullptr;
            continue;
        }
        if (kt.fbTarget != 0) {
            const Attachment a = attachmentOf(pass, kt.fbTarget - 1u);
            if (a.texture == nullptr) {
                return refuse(why, name() + " reads [[color(" + n(kt.fbTarget - 1u) + ")]] through framebuffer fetch and the pass has no colour attachment " +
                                       n(kt.fbTarget - 1u));
            }
            if (a.slice != 0) {
                return refuse(why, name() + " reads [[color(" + n(kt.fbTarget - 1u) + ")]] through framebuffer fetch from slice " + n(a.slice) +
                                       ": a fetch from a layer, face or plane past the first is not served");
            }
            TexConst d = a.texture->levelDescriptor(a.level);
            if (gmem != nullptr) {
                d.dword[0] &= ~(A6XX_TEX_CONST_0_TILE_MODE__MASK | A6XX_TEX_CONST_0_SWAP__MASK);
                d.dword[0] |= A6XX_TEX_CONST_0_TILE_MODE(TILE6_2);
                d.dword[2] = A6XX_TEX_CONST_2_TYPE(A6XX_TEX_2D) | A6XX_TEX_CONST_2_PITCH(gmem->binW * a.texture->info().bytesPerPixel);
                d.dword[3] = 0;
                d.dword[4] = gmem->base[kt.fbTarget - 1u];
                d.dword[5] &= A6XX_TEX_CONST_5_DEPTH__MASK;
                for (uint32_t w = 6; w < 16; w++) d.dword[w] = 0;
            }
            std::memcpy(texCpu + t * 64, d.dword, 64);
            cache.textures[t] = a.texture;
            continue;
        }
        if (t >= b.textures.size() || b.textures[t] == nullptr) {
            return refuse(why, name() + ": no texture bound at index " + n(t));
        }
        const Texture* tex = b.textures[t];
        if (!kt.isNull && ((b.nullMask >> t) & 1) == 0) {
            if (!tex->isShaped(kt)) {
                return refuse(why, name() + " samples texture " + n(t) + " as " +
                                       (kt.dim == kTexDim1D ? "1D" : kt.dim == kTexDim2D ? "2D" : kt.dim == kTexDim3D ? "3D" : kt.dim == kTexDimCube ? "a cube" : kt.dim == kTexDimMS ? "2D multisample" : "another kind") +
                                       (kt.isArray ? " array" : "") + " and texture " + n(t) + " is of type " + n(uint32_t(tex->type())) +
                                       ": 1D, 2D, 2D array, 2D multisample, cube and 3D, each as itself, are served in a draw");
            }
            if (kt.element != tex->info().element) {
                return refuse(why, "texture " + n(t) + " is " + tex->info().name + " (" + elementOf(tex->info().element) + "); " + name() + " reads it as texture2d<" +
                                       elementOf(kt.element) + ">");
            }
            if ((tex->usage() & kTextureUsageRead) == 0) {
                return refuse(why, "texture " + n(t) + " was made without shader-read usage; " + name() + " samples it");
            }
        }
        std::memcpy(texCpu + t * 64, tex->sampledDescriptor().dword, 64);
        cache.textures[t] = tex;
    }
    sampPresentMask = 0;
    for (uint32_t m = 0; m < numSamp; m++) {
        if (((k.samplerMask >> m) & 1) == 0 || m >= b.samplers.size() || b.samplers[m] == nullptr) {
            std::memset(sampCpu + m * 16, 0, 16);
            continue;
        }
        sampPresentMask |= 1u << m;
        std::memcpy(sampCpu + m * 16, b.samplers[m]->words, 16);
        std::memcpy(cache.sampWords[m], b.samplers[m]->words, 16);
    }

    if (tDrawGroup.size() != 0) tDrawGroup.clear();
    const uint32_t opcode = isFs ? uint32_t(CP_LOAD_STATE6_FRAG) : uint32_t(CP_LOAD_STATE6_GEOM);
    const a6xx_state_block sb = isFs ? SB6_FS_TEX : SB6_VS_TEX;
    const uint32_t regSamp = isFs ? REG_A6XX_SP_FS_TEX_SAMP : REG_A6XX_SP_VS_TEX_SAMP;
    const uint32_t regConst = isFs ? REG_A6XX_SP_FS_TEX_CONST : REG_A6XX_SP_VS_TEX_CONST;
    const uint32_t regCount = isFs ? REG_A6XX_SP_FS_TEX_COUNT : REG_A6XX_SP_VS_TEX_COUNT;
    uint32_t w[3] = {loadState6_0(0, ST6_SHADER, SS6_INDIRECT, sb, numSamp), CP_LOAD_STATE6_1_EXT_SRC_ADDR(uint32_t(sampGpu)),
                     CP_LOAD_STATE6_2_EXT_SRC_ADDR_HI(uint32_t(sampGpu >> 32))};
    tDrawGroup.packet(opcode, w, 3);
    reg64(tDrawGroup, regSamp, sampGpu);
    uint32_t tc[3] = {loadState6_0(0, ST6_CONSTANTS, SS6_INDIRECT, sb, numTex), CP_LOAD_STATE6_1_EXT_SRC_ADDR(uint32_t(texGpu)),
                      CP_LOAD_STATE6_2_EXT_SRC_ADDR_HI(uint32_t(texGpu >> 32))};
    tDrawGroup.packet(opcode, tc, 3);
    reg64(tDrawGroup, regConst, texGpu);
    reg(tDrawGroup, regCount, numTex);
    if (!allocGroupStream(&groups, tDrawGroup, outAddr, outCount, why)) return false;

    cache.valid = true;
    cache.kernel = &k;
    cache.numTex = numTex;
    cache.numSamp = numSamp;
    cache.nullMask = b.nullMask;
    cache.gmem = gmem != nullptr;
    cache.gmemBinW = gmem != nullptr ? gmem->binW : 0;
    cache.sampPresentMask = sampPresentMask;
    cache.addr = *outAddr;
    cache.words = *outCount;
    return true;
}

bool emitGroupedDraw(pm4::Stream& stream, const Program& program, const ProgramMemo::StaticInfo& si,
                     const RenderPass& pass, const Draw& draw, const Bindings& vsBindings, const Bindings& fsBindings,
                     uint64_t vsProgram, uint64_t fsProgram, uint64_t table, uint8_t* tableCpu, std::string* why,
                     const Options& o, const GmemPlan* gmem, bool afterFetch, StateGroups* groups) {
    drawprof::Clock clock;
    if (drawprof::inDual) clock.last = 0;
    if (tDrawGroup.chipId() != stream.chipId()) tDrawGroup = pm4::Stream(stream.chipId());
    const bool g7 = stream.gen7();
    const Stage& vs = program.vs;
    const Stage& fs = program.fs;

    static thread_local PassDrawState tLocalPs;
    if (groups->passState == nullptr) tLocalPs.reset();
    PassDrawState& ps = groups->passState != nullptr ? *groups->passState : tLocalPs;
    struct LocalPsGuard {
        PassDrawState* p;
        ~LocalPsGuard() {
            if (p != nullptr) {
                p->lastPipeHolder.reset();
                p->lastMemo = nullptr;
            }
        }
    } localPsGuard{groups->passState == nullptr ? &tLocalPs : nullptr};

    uint8_t activeColorMask = 0;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if ((si.fsColorMask >> i) == 0) break;
        if (((si.fsColorMask >> i) & 1) == 0) continue;
        if ((i == 1 && fs.dualSrcBlend) || attachmentOf(pass, i).texture != nullptr) activeColorMask |= 1u << i;
    }

    // --- private memory check (only when a stage actually uses private memory) ---
    PrivateMemory vsPm{}, fsPm{};
    if (si.hasVsPvtMem) {
        const PrivateMemory& pm = vsBindings.privateMemory;
        if (pm.address == 0) {
            return refuse(why, std::string(stageName(vs)) + " wants " + n(vs.k.pvtmemSize) + " bytes of private memory a fiber and none is bound");
        }
        if (pm.perFiber < vs.k.pvtmemSize || pm.perWave != vs.k.pvtmemPerWave || pm.address % 32 != 0) {
            return refuse(why, std::string(stageName(vs)) + " wants " + n(vs.k.pvtmemSize) + " bytes a fiber" + (vs.k.pvtmemPerWave ? " laid out a wave" : "") +
                                   ": the private memory bound has " + n(pm.perFiber) + (pm.perWave ? " laid out a wave" : "") + " at " + n(pm.address));
        }
        vsPm = pm;
    }
    if (si.hasFsPvtMem) {
        const PrivateMemory& pm = fsBindings.privateMemory;
        if (pm.address == 0) {
            return refuse(why, std::string(stageName(fs)) + " wants " + n(fs.k.pvtmemSize) + " bytes of private memory a fiber and none is bound");
        }
        if (pm.perFiber < fs.k.pvtmemSize || pm.perWave != fs.k.pvtmemPerWave || pm.address % 32 != 0) {
            return refuse(why, std::string(stageName(fs)) + " wants " + n(fs.k.pvtmemSize) + " bytes a fiber" + (fs.k.pvtmemPerWave ? " laid out a wave" : "") +
                                   ": the private memory bound has " + n(pm.perFiber) + (pm.perWave ? " laid out a wave" : "") + " at " + n(pm.address));
        }
        fsPm = pm;
    }

    // --- target & attachment compatibility ---
    if (!groups->passChecked && !checkTarget(pass, why)) return false;
    const Texture* firstAtt = firstAttachment(pass);
    const uint32_t samples = firstAtt->samples();
    const bool dual = fs.dualSrcBlend != 0;
    const uint32_t numRt = dual ? 1u : std::max<uint32_t>(fs.numColorOutputs, 1);
    const uint32_t numOut = dual ? 2u : numRt;

    BlendWords blends[kMaxColorOutputs] = {};
    uint32_t blendMask = 0;
    for (uint32_t i = 0; i < numRt; i++) {
        if (((activeColorMask >> i) & 1) == 0) continue;
        const Texture* t = attachmentOf(pass, i).texture;
        if (t == nullptr) {
            return refuse(why, std::string(stageName(fs)) + " writes [[color(" + n(i) + ")]] and the pass has no colour attachment " + n(i));
        }
        const FormatInfo& f = t->info();
        const uint8_t fsClass = si.fsColorClass[i];
        const uint8_t formatClass = f.element == kElemFloat ? kElemFloat : kElemUint;
        if ((fsClass == kElemFloat) != (formatClass == kElemFloat)) {
            return refuse(why, std::string(stageName(fs)) + " returns " + (fsClass == kElemFloat ? "floats" : "integers") + " into " + f.name +
                                   (i != 0 ? " (colour attachment " + n(i) + ")" : std::string()) + ", which holds " +
                                   (formatClass == kElemFloat ? "floats" : "integers"));
        }
        const ColorBlend& cb = i == 0 ? program.blend : program.moreBlend[i - 1];
        if (cb.enabled && !dual) {
            const uint32_t factors[4] = {cb.srcRgb, cb.dstRgb, cb.srcAlpha, cb.dstAlpha};
            static const char* const kWhich[4] = {"source RGB", "destination RGB", "source alpha", "destination alpha"};
            for (int fk = 0; fk < 4; fk++) {
                if (factors[fk] >= 15 && factors[fk] <= 18) {
                    return refuse(why, std::string("the ") + kWhich[fk] + " blend factor " + n(factors[fk]) + " reads a second source colour, and " +
                                           stageName(fs) + " writes none ([[color(0), index(1)]])");
                }
            }
        }
        if (!blendWords(cb, f, &blends[i], why)) {
            return i == 0 ? false : refuse(why, "colour attachment " + n(i) + ": " + *why);
        }
        if (blends[i].enabled) blendMask |= 1u << i;
    }

    // --- per-draw dynamic validation ---
    for (int i = 0; i < 4; i++) {
        if (!std::isfinite(draw.blendColor[i])) {
            return refuse(why, "a blend colour with a non-finite channel (channel " + n(uint32_t(i)) + ")");
        }
    }
    if (draw.depth.compare > 7) {
        return refuse(why, "depth compare function " + n(draw.depth.compare) + ": MTLCompareFunction runs Never 0 to Always 7");
    }
    const bool depthTest = draw.depth.compare != 7 || draw.depth.write;
    const StencilState& st = draw.stencil;
    if (st.enabled && pass.stencil == nullptr) {
        return refuse(why, "a stencil test with no stencil attachment");
    }
    if (st.enabled) {
        for (const StencilFace* f : {&st.front, &st.back}) {
            if (f->compare > 7 || f->stencilFail > 7 || f->depthFail > 7 || f->pass > 7) {
                return refuse(why, "a stencil face of compare " + n(f->compare) + " and operations " + n(f->stencilFail) + " / " + n(f->depthFail) + " / " + n(f->pass) +
                                       ": MTLCompareFunction and MTLStencilOperation run 0 to 7");
            }
        }
    }
    if (depthTest && pass.depth == nullptr) {
        return refuse(why, "a depth test (compare " + n(draw.depth.compare) + (draw.depth.write ? ", write" : "") + ") with no depth attachment");
    }
    pc_di_primtype prim = DI_PT_TRILIST;
    switch (draw.primitive) {
    case Primitive::kTriangle: prim = DI_PT_TRILIST; break;
    case Primitive::kTriangleStrip: prim = DI_PT_TRISTRIP; break;
    case Primitive::kLine: prim = DI_PT_LINELIST; break;
    case Primitive::kLineStrip: prim = DI_PT_LINESTRIP; break;
    case Primitive::kPoint: prim = DI_PT_POINTLIST; break;
    default:
        return refuse(why, "primitive " + n(uint32_t(draw.primitive)) + ": MTLPrimitiveType is Point (0), Line (1), LineStrip (2), Triangle (3) or TriangleStrip (4)");
    }
    const bool indirect = draw.indirect != nullptr;
    if (indirect) {
        const uint64_t words = draw.indexBuffer != nullptr ? 5 : 4;
        if (draw.indirectOffset % 4 != 0 || draw.indirectOffset > draw.indirect->length() ||
            4 * words > draw.indirect->length() - draw.indirectOffset) {
            return refuse(why, "an indirect draw's arguments at " + n(draw.indirectOffset) + " of a " + n(draw.indirect->length()) + "-byte buffer: " + n(words) +
                                   " words inside it, at a multiple of 4");
        }
        if (vs.k.driverParamsOffsetVec4 == 0) {
            return refuse(why, std::string(stageName(vs)) + " reads its base vertex and instance from c0, which an indirect draw cannot write (DST_OFF 0 is none)");
        }
    } else if (draw.vertexCount == 0) {
        return refuse(why, "a draw of 0 vertices");
    } else if (draw.instanceCount == 0) {
        return refuse(why, "a draw of 0 instances");
    }
    if (draw.visibilityMode > 2) {
        return refuse(why, "visibility result mode " + n(draw.visibilityMode) + ": MTLVisibilityResultMode is Disabled (0), Boolean (1) or Counting (2)");
    }
    if (draw.visibilityMode != 0) {
        if (draw.visibility == nullptr) {
            return refuse(why, "a visibility result mode and no visibility result buffer in the pass");
        }
        if (draw.visibilityOffset % 8 != 0 || draw.visibilityOffset > draw.visibility->length() ||
            8 > draw.visibility->length() - draw.visibilityOffset) {
            return refuse(why, "a visibility result at offset " + n(draw.visibilityOffset) + ": a multiple of 8 with its 8 bytes inside the " +
                                   n(draw.visibility->length()) + "-byte buffer");
        }
    }
    uint64_t maxIndices = 0;
    if (draw.indexBuffer != nullptr) {
        if (draw.indexType > 1) {
            return refuse(why, "index type " + n(draw.indexType) + ": MTLIndexType is UInt16 (0) or UInt32 (1)");
        }
        const uint32_t indexSize = draw.indexType == 0 ? 2 : 4;
        if (draw.indexOffset % indexSize != 0 || draw.indexOffset > draw.indexBuffer->length()) {
            return refuse(why, "an index buffer offset of " + n(draw.indexOffset) + ": a multiple of the index size (" + n(indexSize) + ") inside the buffer");
        }
        maxIndices = (draw.indexBuffer->length() - draw.indexOffset) / indexSize;
        if (!indirect && draw.vertexCount > maxIndices) {
            return refuse(why, "a draw of " + n(draw.vertexCount) + " indices from an index buffer holding " + n(maxIndices) + " past its offset");
        }
        if (draw.baseVertex < 0) {
            return refuse(why, "a base vertex of " + std::to_string(draw.baseVertex) + ": a negative one is not served (VFD_INDEX_OFFSET is added unsigned)");
        }
        if (maxIndices > 0xffffffffull) maxIndices = 0xffffffffull;
    }
    if (draw.cullMode > 2 || draw.winding > 1) {
        return refuse(why, "cull mode " + n(draw.cullMode) + ", winding " + n(draw.winding) + ": MTLCullMode is 0 to 2, MTLWinding 0 or 1");
    }
    const auto [W, H] = windowOf(pass);
    const Viewport& vp = draw.viewport;
    if (!finite(vp.x) || !finite(vp.y) || !finite(vp.width) || !finite(vp.height) || !finite(vp.znear) || !finite(vp.zfar)) {
        return refuse(why, "a viewport with a non-finite value");
    }
    if (!(vp.width > 0.0) || !(vp.height > 0.0)) {
        return refuse(why, "a viewport of " + n(uint64_t(std::max(vp.width, 0.0))) + " x " + n(uint64_t(std::max(vp.height, 0.0))) + " pixels: both sides must be positive");
    }
    if (vp.x >= double(W) || vp.y >= double(H) || vp.x + vp.width <= 0.0 || vp.y + vp.height <= 0.0) {
        return refuse(why, "viewport (" + std::to_string(vp.x) + ", " + std::to_string(vp.y) + ", " + std::to_string(vp.width) + ", " + std::to_string(vp.height) +
                               ") covers no pixel of the " + n(W) + " x " + n(H) + " target");
    }
    Scissor sc = draw.scissor;
    if (sc.width == 0) {
        sc = Scissor{0, 0, W, H};
    } else if (sc.height == 0) {
        return refuse(why, "a scissor of " + n(sc.width) + " x 0 pixels: an empty scissor draws nothing (width 0 means the whole target)");
    } else if (uint64_t(sc.x) + sc.width > W || uint64_t(sc.y) + sc.height > H) {
        return refuse(why, "scissor (" + n(sc.x) + ", " + n(sc.y) + ", " + n(sc.width) + ", " + n(sc.height) + ") lies outside the " + n(W) + " x " + n(H) + " target");
    }
    clock.mark(drawprof::kCheck);

    // --- vertex attributes & VB group (10) ---
    uint32_t newCount[PassDrawState::kNumGroups] = {};
    uint64_t newAddr[PassDrawState::kNumGroups] = {};
    VertexFetch fetch;
    if (si.vsAttrCount != 0) {
        if (!vertexFetch(vs, program.vertexDescriptor, draw, vsBindings, &fetch, why)) return false;
        if (o.vfd) {
            PassDrawState::VbEntry curVb[kMaxVertexBuffers];
            uint32_t vbN = 0;
            for (uint32_t bi = 0; bi < kMaxVertexBuffers; bi++) {
                if (!fetch.used[bi]) continue;
                curVb[vbN++] = PassDrawState::VbEntry{bi, fetch.size[bi], fetch.stride[bi], fetch.base[bi]};
            }
            bool vbHit = ps.hasVb && ps.vbCount == vbN;
            for (uint32_t i = 0; vbHit && i < vbN; i++) {
                const auto &a = curVb[i], &bk = ps.vb[i];
                if (a.bi != bk.bi || a.size != bk.size || a.stride != bk.stride || a.base != bk.base) vbHit = false;
            }
            if (vbHit) {
                newAddr[gVb] = ps.vbAddr;
                newCount[gVb] = ps.vbWords;
            } else {
                tDrawGroup.clear();
                for (uint32_t i = 0; i < vbN; i++) {
                    const auto& e = curVb[i];
                    regs(tDrawGroup, regVfdFetchBase(e.bi), {uint32_t(e.base), uint32_t(e.base >> 32), e.size, e.stride});
                }
                if (!allocGroupStream(groups, tDrawGroup, &newAddr[gVb], &newCount[gVb], why)) return false;
                ps.hasVb = true;
                ps.vbCount = vbN;
                for (uint32_t i = 0; i < vbN; i++) ps.vb[i] = curVb[i];
                ps.vbAddr = newAddr[gVb];
                ps.vbWords = newCount[gVb];
            }
        }
    }

    // --- pipeline draw-state groups (0, 1, 7, 8, 28, 29) ---
    groups->grouped = true;
    const uint32_t totalIbos = std::max(si.vsIboCount, si.fsIboCount > program.fsIboBase ? si.fsIboCount : 0u);
    uint32_t attached = 0;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) attached |= attachmentOf(pass, i).texture != nullptr ? 1u << i : 0u;
    const uint32_t keyWord0 = attached | (pass.depth != nullptr ? 1u : 0u) << 8 | (g7 ? 1u : 0u) << 9 | (dual ? 1u : 0u) << 10 |
                              numRt << 12 | blendMask << 16;
    const bool zeroFsTexInCfg = o.programConfig && o.fsTextures && si.fsNumTex == 0;
    const bool zeroVsTexInCfg = o.programConfig && o.vsTextures && si.vsNumTex == 0;
    const uint32_t keyWord1 = uint32_t(o.programConfig) | uint32_t(o.programVs) << 1 | uint32_t(o.programFs) << 2 |
                              uint32_t(o.vfd) << 3 | uint32_t(o.vpc) << 4 | uint32_t(o.fsInputs) << 5 |
                              uint32_t(o.fsOutputs) << 6 | uint32_t(o.blendZsa) << 7 |
                              uint32_t(zeroFsTexInCfg) << 8 | uint32_t(zeroVsTexInCfg) << 9 |
                              uint32_t(activeColorMask) << 16;

    uint64_t pipeAddress[ProgramMemo::kPipelineGroups] = {};
    uint32_t pipeCount[ProgramMemo::kPipelineGroups] = {};
    std::shared_ptr<Buffer> pipeHolder;

    auto sameBlend = [](const ColorBlend& a, const ColorBlend& b) {
        return a.enabled == b.enabled && a.rgbOp == b.rgbOp && a.alphaOp == b.alphaOp &&
               a.srcRgb == b.srcRgb && a.dstRgb == b.dstRgb && a.srcAlpha == b.srcAlpha &&
               a.dstAlpha == b.dstAlpha && a.writeMask == b.writeMask;
    };
    auto samePvt = [](const PrivateMemory& a, const PrivateMemory& b) {
        return a.address == b.address && a.perFiber == b.perFiber && a.perSp == b.perSp && a.perWave == b.perWave;
    };

    bool fastPipeHit = ps.hasLastPipe && ps.lastMemo == program.memo.get() &&
                       ps.lastVsProgram == vsProgram && ps.lastFsProgram == fsProgram &&
                       ps.lastPipeKey0 == keyWord0 && ps.lastPipeKey1 == keyWord1 &&
                       (!si.hasVsPvtMem || samePvt(ps.lastVsPvt, vsPm)) &&
                       (!si.hasFsPvtMem || samePvt(ps.lastFsPvt, fsPm)) &&
                       sameBlend(ps.lastBlend, program.blend) &&
                       ps.lastMoreBlendCount == numRt - 1 &&
                       !ps.lastHasAttrs && si.vsAttrCount == 0 &&
                       ps.lastPipeHolder != nullptr;
    if (fastPipeHit && numRt > 1) {
        for (uint32_t i = 0; i < numRt - 1; i++) {
            if (!sameBlend(ps.lastMoreBlend[i], program.moreBlend[i])) { fastPipeHit = false; break; }
        }
    }

    if (fastPipeHit) {
        pipeHolder = ps.lastPipeHolder;
        std::memcpy(pipeAddress, ps.pipeAddress, sizeof pipeAddress);
        std::memcpy(pipeCount, ps.pipeCount, sizeof pipeCount);
    } else {
        uint32_t keyBuf[192];
        uint32_t keyLen = 0;
        auto pushKey = [&](uint32_t v) { keyBuf[keyLen++] = v; };
        pushKey(uint32_t(groups->domain));
        pushKey(uint32_t(groups->domain >> 32));
        pushKey(keyWord0);
        pushKey(keyWord1);
        pushKey(totalIbos);
        pushKey(uint32_t(vsProgram));
        pushKey(uint32_t(vsProgram >> 32));
        pushKey(uint32_t(fsProgram));
        pushKey(uint32_t(fsProgram >> 32));
        for (const PrivateMemory& pm : {vsPm, fsPm}) {
            pushKey(uint32_t(pm.address));
            pushKey(uint32_t(pm.address >> 32));
            pushKey(pm.perFiber);
            pushKey(pm.perSp);
            pushKey(uint32_t(pm.perWave));
        }
        for (uint32_t i = 0; i < numRt; i++) {
            pushKey(blends[i].mrtControl);
            pushKey(blends[i].mrtBlendControl);
        }
        pushKey(fetch.count);
        for (uint32_t loc = 0; loc < fetch.count; loc++) {
            pushKey(fetch.decode[loc]);
            pushKey(fetch.stepRate[loc]);
            pushKey(fetch.dest[loc]);
        }
        uint64_t keyHash = 0xcbf29ce484222325ull;
        for (uint32_t i = 0; i < keyLen; i++) keyHash = (keyHash ^ keyBuf[i]) * 0x100000001b3ull;

        bool build = true;
        {
            std::lock_guard<std::mutex> g(program.memo->lock);
            for (auto& s : program.memo->groupSets) {
                if (s->keyHash == keyHash && s->key.size() == keyLen && std::memcmp(s->key.data(), keyBuf, 4ull * keyLen) == 0) {
                    pipeHolder = s->holder.lock();
                    if (pipeHolder == nullptr) break;
                    std::memcpy(pipeAddress, s->address, sizeof pipeAddress);
                    std::memcpy(pipeCount, s->count, sizeof pipeCount);
                    build = false;
                    break;
                }
            }
        }
        if (build) {
            Linkage link{};
            if (!render::link(vs, fs, &link, why)) return false;
            if (link.cnt == 0 || link.cnt > kMaxStageOutputs || link.positionLoc == kLocNone || link.maxLoc == 0) {
                return refuse(why, "the link of " + std::string(stageName(vs)) + " and " + stageName(fs) + " has no position entry");
            }
            for (pm4::Stream& s : tPipe) {
                if (s.chipId() != stream.chipId()) s = pm4::Stream(stream.chipId());
                s.clear();
            }
            if (o.programConfig) {
                pm4::Stream& sCfg = tPipe[kSlotConfig];
                reg(sCfg, REG_A6XX_HLSQ_INVALIDATE_CMD,
                    A6XX_HLSQ_INVALIDATE_CMD_VS_STATE | A6XX_HLSQ_INVALIDATE_CMD_HS_STATE | A6XX_HLSQ_INVALIDATE_CMD_DS_STATE |
                        A6XX_HLSQ_INVALIDATE_CMD_GS_STATE | A6XX_HLSQ_INVALIDATE_CMD_FS_STATE | A6XX_HLSQ_INVALIDATE_CMD_GFX_IBO |
                        (g7 && totalIbos != 0 ? gen7::A7XX_HLSQ_INVALIDATE_CMD_GFX_BINDLESS(0xff) : 0u));
                const uint32_t vsBindlessIbo = g7 && si.vsIboCount != 0 ? A6XX_SP_VS_CONFIG_BINDLESS_IBO : 0u;
                const uint32_t fsBindlessIbo = g7 && si.fsIboCount != 0 ? A6XX_SP_VS_CONFIG_BINDLESS_IBO : 0u;
                reg(sCfg, REG_A6XX_SP_VS_CONFIG, spXsConfig(vs.k.numSamp, vs.k.numSamp, si.vsIboCount) | vsBindlessIbo);
                reg(sCfg, REG_A6XX_HLSQ_VS_CNTL, hlsqVsCntl(vs.k.constlen));
                reg(sCfg, REG_A6XX_SP_HS_CONFIG, 0);
                reg(sCfg, REG_A6XX_HLSQ_HS_CNTL, 0);
                reg(sCfg, REG_A6XX_SP_DS_CONFIG, 0);
                reg(sCfg, REG_A6XX_HLSQ_DS_CNTL, 0);
                reg(sCfg, REG_A6XX_SP_GS_CONFIG, 0);
                reg(sCfg, REG_A6XX_HLSQ_GS_CNTL, 0);
                reg(sCfg, REG_A6XX_SP_FS_CONFIG, spXsConfig(fs.k.numSamp, fs.k.numSamp, si.fsIboCount) | fsBindlessIbo);
                reg(sCfg, REG_A6XX_HLSQ_FS_CNTL, hlsqFsCntl(fs.k.constlen));
                if (totalIbos == 0) reg(sCfg, REG_A6XX_SP_IBO_COUNT, 0);
                if (zeroFsTexInCfg) reg(sCfg, REG_A6XX_SP_FS_TEX_COUNT, 0);
                if (zeroVsTexInCfg) reg(sCfg, REG_A6XX_SP_VS_TEX_COUNT, 0);
            }
            auto emitStagePipe = [&](const Stage& st, uint64_t address, const PrivateMemory& pm, uint32_t ctrlReg0,
                                     uint32_t regCtrl0, uint32_t regInstrlen, uint32_t regObjFirstExec, uint32_t regHwStackOffset,
                                     pm4::Stream& pipe) {
                reg(pipe, regCtrl0, ctrlReg0);
                reg(pipe, regInstrlen, st.k.instrlen);
                regs(pipe, regObjFirstExec,
                     {0, uint32_t(address), uint32_t(address >> 32), A6XX_SP_CS_PVT_MEM_PARAM_MEMSIZEPERITEM(pm.perFiber),
                      uint32_t(pm.address), uint32_t(pm.address >> 32),
                      A6XX_SP_CS_PVT_MEM_SIZE_TOTALPVTMEMSIZE(pm.perSp) | (pm.perWave ? A6XX_SP_CS_PVT_MEM_SIZE_PERWAVEMEMLAYOUT : 0u)});
                reg(pipe, regHwStackOffset, A6XX_SP_CS_PVT_MEM_HW_STACK_OFFSET_OFFSET(pm.perSp));
                if (g7) {
                    gen7::raw(pipe, st.kind == kStageVertex ? 0xa82du : 0xaa01u, 0);
                } else {
                    loadIndirect(pipe, st, ST6_SHADER, 0, std::min(st.k.instrlen, kInstrCacheSize), address);
                }
                if (st.k.numImmediates != 0) {
                    std::vector<uint32_t> imm(st.k.immediates, st.k.immediates + st.k.numImmediates);
                    imm.resize((imm.size() + 3) & ~size_t(3), 0);
                    loadDirect(pipe, st, ST6_CONSTANTS, st.k.immediatesOffsetVec4, uint32_t(imm.size() / 4), imm.data(), uint32_t(imm.size()));
                }
            };
            if (o.programVs) {
                emitStagePipe(vs, vsProgram, vsPm,
                              spVsCtrlReg0(uint32_t(vs.k.maxReg + 1), uint32_t(vs.k.maxHalfReg + 1), vs.k.branchstackHw, vs.k.mergedRegs, vs.k.earlyPreamble),
                              REG_A6XX_SP_VS_CTRL_REG0, REG_A6XX_SP_VS_INSTRLEN, REG_A6XX_SP_VS_OBJ_FIRST_EXEC_OFFSET, REG_A6XX_SP_VS_PVT_MEM_HW_STACK_OFFSET,
                              tPipe[kSlotVs]);
            }
            if (o.vfd) {
                reg(tPipe[kSlotVs], REG_A6XX_PC_MULTIVIEW_CNTL, 0);
                reg(tPipe[kSlotVs], REG_A6XX_VFD_MULTIVIEW_CNTL, 0);
                regs(tPipe[kSlotVs], REG_A6XX_VFD_CONTROL_0,
                     {A6XX_VFD_CONTROL_0_FETCH_CNT(fetch.count) | A6XX_VFD_CONTROL_0_DECODE_CNT(fetch.count),
                      vfdControl1(vs.vertexIdRegid, vs.instanceIdRegid, kRegidNone, kRegidNone), vfdControl2None(),
                      vfdControl3None(), vfdControl4None(), vfdControl5None(), 0});
                if (fetch.count != 0) {
                    std::vector<uint32_t> dec, dst;
                    for (uint32_t loc = 0; loc < fetch.count; loc++) {
                        dec.push_back(fetch.decode[loc]);
                        dec.push_back(fetch.stepRate[loc]);
                        dst.push_back(fetch.dest[loc]);
                    }
                    tPipe[kSlotVertexInput].registers(REG_A6XX_VFD_DECODE_INSTR, dec.data(), uint32_t(dec.size()));
                    tPipe[kSlotVertexInput].registers(REG_A6XX_VFD_DEST_CNTL_INSTR, dst.data(), uint32_t(dst.size()));
                }
            }
            if (o.programFs) {
                const a6xx_threadsize fsThreads = fs.k.doubleThreadsize ? THREAD128 : THREAD64;
                emitStagePipe(fs, fsProgram, fsPm,
                              spFsCtrlReg0(uint32_t(fs.k.maxReg + 1), uint32_t(fs.k.maxHalfReg + 1), fs.k.branchstackHw, fsThreads, fs.totalIn != 0,
                                           fs.needFullQuad != 0, fs.needPixlod != 0, fs.k.earlyPreamble, fs.k.mergedRegs),
                              REG_A6XX_SP_FS_CTRL_REG0, REG_A6XX_SP_FS_INSTRLEN, REG_A6XX_SP_FS_OBJ_FIRST_EXEC_OFFSET, REG_A6XX_SP_FS_PVT_MEM_HW_STACK_OFFSET,
                              tPipe[kSlotFs]);
            }
            emitVpcAndFsSteps(tPipe[kSlotVpc], tPipe[kSlotFs], fs, link, activeColorMask, numRt, numOut, pass.depth != nullptr, dual, g7, o);
            if (o.blendZsa) {
                pm4::Stream& sBlend = tPipe[kSlotBlend];
                reg(sBlend, REG_A6XX_SP_BLEND_CNTL,
                    A6XX_SP_BLEND_CNTL_ENABLE_BLEND(blendMask) | A6XX_SP_BLEND_CNTL_UNK8 | (dual ? A6XX_SP_BLEND_CNTL_DUAL_COLOR_IN_ENABLE : 0u));
                reg(sBlend, REG_A6XX_RB_BLEND_CNTL,
                    rbBlendCntl(true) | A6XX_RB_BLEND_CNTL_ENABLE_BLEND(blendMask) | (dual ? A6XX_RB_BLEND_CNTL_DUAL_COLOR_IN_ENABLE : 0u));
                for (uint32_t i = 0; i < numRt; i++) {
                    regs(sBlend, regRbMrt(REG_A6XX_RB_MRT_CONTROL, i), {blends[i].mrtControl, blends[i].mrtBlendControl});
                }
            }
            std::vector<uint32_t> all;
            uint32_t at[ProgramMemo::kPipelineGroups];
            for (uint32_t i = 0; i < ProgramMemo::kPipelineGroups; i++) {
                at[i] = uint32_t(all.size());
                pipeCount[i] = uint32_t(tPipe[i].size());
                all.insert(all.end(), tPipe[i].words().begin(), tPipe[i].words().end());
            }
            uint64_t base = 0;
            if (!groups->persist(all.data(), uint32_t(all.size()), &base, &pipeHolder, why)) return false;
            if (drawprof::on) drawprof::groupSetsMade++;
            auto set = std::make_unique<ProgramMemo::GroupSet>();
            set->key.assign(keyBuf, keyBuf + keyLen);
            set->keyHash = keyHash;
            set->holder = pipeHolder;
            for (uint32_t i = 0; i < ProgramMemo::kPipelineGroups; i++) {
                pipeAddress[i] = base + 4ull * at[i];
                set->address[i] = pipeAddress[i];
                set->count[i] = pipeCount[i];
            }
            std::lock_guard<std::mutex> g(program.memo->lock);
            auto& sets = program.memo->groupSets;
            auto same = std::find_if(sets.begin(), sets.end(), [&](const std::unique_ptr<ProgramMemo::GroupSet>& s) {
                return s->keyHash == keyHash && s->key.size() == keyLen && std::memcmp(s->key.data(), keyBuf, 4ull * keyLen) == 0;
            });
            if (same != sets.end()) *same = std::move(set);
            else if (sets.size() < ProgramMemo::kMaxGroupSets) sets.push_back(std::move(set));
            else sets[program.memo->nextGroupSet++ % ProgramMemo::kMaxGroupSets] = std::move(set);
        }
        ps.hasLastPipe = true;
        ps.lastMemo = program.memo.get();
        ps.lastVsProgram = vsProgram;
        ps.lastFsProgram = fsProgram;
        ps.lastPipeKey0 = keyWord0;
        ps.lastPipeKey1 = keyWord1;
        ps.lastVsPvt = vsPm;
        ps.lastFsPvt = fsPm;
        ps.lastBlend = program.blend;
        ps.lastMoreBlendCount = numRt - 1;
        for (uint32_t i = 0; i < numRt - 1; i++) ps.lastMoreBlend[i] = program.moreBlend[i];
        ps.lastHasAttrs = si.vsAttrCount != 0;
        std::memcpy(ps.pipeAddress, pipeAddress, sizeof pipeAddress);
        std::memcpy(ps.pipeCount, pipeCount, sizeof pipeCount);
        ps.lastPipeHolder = pipeHolder;
    }
    groups->use(pipeHolder);
    for (uint32_t i = 0; i < ProgramMemo::kPipelineGroups; i++) {
        newAddr[kPipeToAllIdx[i]] = pipeAddress[i];
        newCount[kPipeToAllIdx[i]] = pipeCount[i];
    }

    // --- CONSTS group (11): pushed constant ranges & UBO descriptors for VS + FS ---
    static thread_local std::vector<PushedRange> tVsRangesG, tFsRangesG;
    static thread_local std::vector<uint32_t> tRangeWordsG;
    static thread_local std::vector<uint32_t> tVsUbosG, tFsUbosG;
    const bool hasAnyConsts = (o.programVs && (vs.k.numUboRanges != 0 || vs.k.numUbos != 0)) ||
                              (o.programFs && (fs.k.numUboRanges != 0 || fs.k.numUbos != 0));
    if (hasAnyConsts) {
        tVsRangesG.clear();
        tFsRangesG.clear();
        tRangeWordsG.clear();
        if (o.programVs && !pushedRanges(vs, vsBindings, &tVsRangesG, &tRangeWordsG, why)) return false;
        if (o.programFs && !pushedRanges(fs, fsBindings, &tFsRangesG, &tRangeWordsG, why)) return false;
        if ((o.programVs && !uboDescriptors(vs, vsBindings, vsProgram, &tVsUbosG, why)) ||
            (o.programFs && !uboDescriptors(fs, fsBindings, fsProgram, &tFsUbosG, why))) {
            return false;
        }
        // Validate any unaligned ranges whose table has no room for copy (same refusal as placeCopies).
        uint32_t checkCopyAt = kConstCopyAt;
        if ((o.programVs && !placeCopies(&tVsRangesG, &tRangeWordsG, &checkCopyAt, vs, why)) ||
            (o.programFs && !placeCopies(&tFsRangesG, &tRangeWordsG, &checkCopyAt, fs, why))) {
            return false;
        }

        const uint32_t uboWordsTotal = (o.programVs ? uint32_t(tVsUbosG.size()) : 0u) + (o.programFs ? uint32_t(tFsUbosG.size()) : 0u);
        const uint32_t pushCount = (o.programVs ? uint32_t(tVsRangesG.size()) : 0u) + (o.programFs ? uint32_t(tFsRangesG.size()) : 0u);
        uint32_t copyBytesTotal = 0;
        uint32_t inlineWordsTotal = 0;
        for (const auto& vec : {&tVsRangesG, &tFsRangesG}) {
            for (const PushedRange& r : *vec) {
                if (r.copy) copyBytesTotal += r.units * 16;
                else if (r.wordsCount != 0) inlineWordsTotal += r.wordsCount;
            }
        }
        // Cache key match when no copy and no large inline payload (and <= limits).
        bool constsHit = ps.hasConsts && ps.constsVsK == &vs.k && ps.constsFsK == &fs.k &&
                         ps.constsVsProg == vsProgram && ps.constsFsProg == fsProgram &&
                         ps.constsUboCount == uboWordsTotal / 2 && ps.constsPushCount == pushCount &&
                         copyBytesTotal == 0 && 4u * inlineWordsTotal <= sizeof(ps.constsPushData);
        if (constsHit) {
            uint32_t ui = 0;
            for (const auto& uv : {std::pair<bool, const std::vector<uint32_t>*>{o.programVs, &tVsUbosG}, {o.programFs, &tFsUbosG}}) {
                if (!uv.first) continue;
                for (size_t i = 0; i < uv.second->size(); i += 2, ui++) {
                    if (ps.constsUbos[ui].base != (*uv.second)[i] || ps.constsUbos[ui].length != (*uv.second)[i + 1]) {
                        constsHit = false;
                        break;
                    }
                }
                if (!constsHit) break;
            }
            uint32_t pi = 0, dataAt = 0;
            for (const auto& rv : {std::pair<bool, const std::vector<PushedRange>*>{o.programVs, &tVsRangesG}, {o.programFs, &tFsRangesG}}) {
                if (!rv.first || !constsHit) continue;
                for (const PushedRange& r : *rv.second) {
                    const uint32_t db = 4u * r.wordsCount;
                    const auto& pk = ps.constsPush[pi++];
                    if (pk.from != r.from || pk.offsetVec4 != r.offsetVec4 || pk.units != r.units || pk.dataBytes != db) {
                        constsHit = false;
                        break;
                    }
                    if (db != 0 && std::memcmp(ps.constsPushData + dataAt, tRangeWordsG.data() + r.wordsOff, db) != 0) {
                        constsHit = false;
                        break;
                    }
                    dataAt += db;
                }
            }
            if (constsHit && dataAt != ps.constsPushDataLen) constsHit = false;
        }
        if (constsHit) {
            newAddr[gConsts] = ps.constsAddr;
            newCount[gConsts] = ps.constsWords;
        } else {
            uint64_t copyGpuBase = 0;
            uint8_t* copyCpuUnused = nullptr;
            if (copyBytesTotal != 0) {
                if (!groups->alloc(copyBytesTotal, 64, &copyGpuBase, &copyCpuUnused, why)) return false;
            }
            uint32_t copyCursor = 0;
            tDrawGroup.clear();
            auto emitStageConsts = [&](const Stage& st, const std::vector<PushedRange>& ranges, const std::vector<uint32_t>& ubos) {
                for (const PushedRange& r : ranges) {
                    if (r.copy) {
                        const uint64_t dst = copyGpuBase + copyCursor;
                        copyCursor += r.units * 16;
                        stream.memcpy(dst, r.from, r.units * 4);
                        stream.packet(pm4::kWaitMemWrites, nullptr, 0);
                        stream.waitForMe();
                        loadIndirect(tDrawGroup, st, ST6_CONSTANTS, r.offsetVec4, r.units, dst);
                    } else if (r.wordsCount != 0) {
                        loadDirect(tDrawGroup, st, ST6_CONSTANTS, r.offsetVec4, r.units, tRangeWordsG.data() + r.wordsOff, r.wordsCount);
                    } else {
                        loadIndirect(tDrawGroup, st, ST6_CONSTANTS, r.offsetVec4, r.units, r.from);
                    }
                }
                if (!ubos.empty()) {
                    loadDirect(tDrawGroup, st, ST6_UBO, 0, uint32_t(ubos.size() / 2), ubos.data(), uint32_t(ubos.size()));
                }
            };
            if (o.programVs) emitStageConsts(vs, tVsRangesG, tVsUbosG);
            if (o.programFs) emitStageConsts(fs, tFsRangesG, tFsUbosG);
            if (!allocGroupStream(groups, tDrawGroup, &newAddr[gConsts], &newCount[gConsts], why)) return false;
            if (copyBytesTotal == 0 && pushCount <= 64 && uboWordsTotal / 2 <= kMaxVertexBuffers * 2 &&
                4u * inlineWordsTotal <= sizeof(ps.constsPushData)) {
                ps.hasConsts = true;
                ps.constsVsK = &vs.k;
                ps.constsFsK = &fs.k;
                ps.constsVsProg = vsProgram;
                ps.constsFsProg = fsProgram;
                ps.constsUboCount = uboWordsTotal / 2;
                uint32_t ui = 0;
                for (const auto& uv : {std::pair<bool, const std::vector<uint32_t>*>{o.programVs, &tVsUbosG}, {o.programFs, &tFsUbosG}}) {
                    if (!uv.first) continue;
                    for (size_t i = 0; i < uv.second->size(); i += 2, ui++) {
                        ps.constsUbos[ui] = PassDrawState::ConstsUboKey{(*uv.second)[i], (*uv.second)[i + 1]};
                    }
                }
                ps.constsPushCount = pushCount;
                uint32_t pi = 0, dataAt = 0;
                for (const auto& rv : {std::pair<bool, const std::vector<PushedRange>*>{o.programVs, &tVsRangesG}, {o.programFs, &tFsRangesG}}) {
                    if (!rv.first) continue;
                    for (const PushedRange& r : *rv.second) {
                        const uint32_t db = 4u * r.wordsCount;
                        ps.constsPush[pi++] = PassDrawState::ConstsPushKey{r.from, r.offsetVec4, r.units, db};
                        if (db != 0) {
                            std::memcpy(ps.constsPushData + dataAt, tRangeWordsG.data() + r.wordsOff, db);
                            dataAt += db;
                        }
                    }
                }
                ps.constsPushDataLen = dataAt;
                ps.constsAddr = newAddr[gConsts];
                ps.constsWords = newCount[gConsts];
            } else {
                ps.hasConsts = false;
            }
        }
    }

    // --- FS_TEX (12) & VS_TEX (13) ---
    if (o.fsTextures && si.fsNumTex != 0) {
        if (!emitStageTexGroup(fs, si.fsNumTex, si.fsNumSamp, fsBindings, pass, gmem, ps.fsTex, *groups, true,
                               &newAddr[gFsTex], &newCount[gFsTex], why)) {
            return false;
        }
    } else if (!o.programConfig && o.fsTextures) {
        tDrawGroup.clear();
        reg(tDrawGroup, REG_A6XX_SP_FS_TEX_COUNT, 0);
        if (!allocGroupStream(groups, tDrawGroup, &newAddr[gFsTex], &newCount[gFsTex], why)) return false;
    }
    if (o.vsTextures && si.vsNumTex != 0) {
        if (!emitStageTexGroup(vs, si.vsNumTex, si.vsNumSamp, vsBindings, pass, nullptr, ps.vsTex, *groups, false,
                               &newAddr[gVsTex], &newCount[gVsTex], why)) {
            return false;
        }
    } else if (!o.programConfig && o.vsTextures) {
        tDrawGroup.clear();
        reg(tDrawGroup, REG_A6XX_SP_VS_TEX_COUNT, 0);
        if (!allocGroupStream(groups, tDrawGroup, &newAddr[gVsTex], &newCount[gVsTex], why)) return false;
    }

    // --- IBO (14) ---
    if (o.programConfig && totalIbos != 0) {
        GfxIbos ibos;
        if (!gfxIbos(vs, vsBindings, fs, fsBindings, program.fsIboBase, 0, &ibos, why)) return false;
        // Patch hole entries to use permanent borderColorBuffer hole instead of per-draw table + kTableHoleAt.
        uint64_t holeAddr = groups->holeAddress;
        if (holeAddr == 0) {
            uint8_t* holeCpu = nullptr;
            if (!groups->alloc(64, 64, &holeAddr, &holeCpu, why)) return false;
            std::memset(holeCpu, 0, 64);
        }
        const TexConst holeDesc = bufferIbo(holeAddr, 1);
        for (const auto& [s, b] : {std::pair<const Stage*, const Bindings*>{&vs, &vsBindings}, {&fs, &fsBindings}}) {
            const uint32_t base = s == &fs ? program.fsIboBase : 0;
            for (uint32_t tableSlot = std::max(base, s->k.numSsbos); tableSlot < gfxIboCount(s->k); tableSlot++) {
                const uint32_t idx = tableSlot - s->k.numSsbos;
                if (!(idx < kMaxTextureSlots && s->k.textures[idx].kind == kTexImage)) {
                    std::memcpy(ibos.words[tableSlot], holeDesc.dword, sizeof holeDesc.dword);
                }
            }
        }
        uint64_t iboGpu = 0;
        uint8_t* iboCpu = nullptr;
        if (!groups->alloc(ibos.count * 64u, 64, &iboGpu, &iboCpu, why)) return false;
        std::memcpy(iboCpu, ibos.words, size_t(ibos.count) * 64);
        tDrawGroup.clear();
        reg(tDrawGroup, REG_A6XX_SP_IBO_COUNT, ibos.count);
        if (g7) {
            gen7::raw(tDrawGroup, gen7::REG_A7XX_SP_BINDLESS_BASE, uint32_t(iboGpu) | gen7::BINDLESS_DESCRIPTOR_64B);
            gen7::raw(tDrawGroup, gen7::REG_A7XX_SP_BINDLESS_BASE + 1, uint32_t(iboGpu >> 32));
            uint32_t w[3] = {loadState6_0(0, ST6_SHADER, SS6_BINDLESS, SB6_IBO, ibos.count), 0, 0};
            tDrawGroup.packet(CP_LOAD_STATE6, w, 3);
        } else {
            uint32_t w[3] = {loadState6_0(0, ST6_SHADER, SS6_INDIRECT, SB6_IBO, ibos.count),
                             CP_LOAD_STATE6_1_EXT_SRC_ADDR(uint32_t(iboGpu)), CP_LOAD_STATE6_2_EXT_SRC_ADDR_HI(uint32_t(iboGpu >> 32))};
            tDrawGroup.packet(CP_LOAD_STATE6, w, 3);
            reg64(tDrawGroup, REG_A6XX_SP_IBO, iboGpu);
        }
        if (!allocGroupStream(groups, tDrawGroup, &newAddr[gIbo], &newCount[gIbo], why)) return false;
    }

    // --- VS_PARAMS (15) ---
    if (vs.k.driverParamsOffsetVec4 >= 0) {
        const uint32_t vStart = draw.indexBuffer != nullptr ? uint32_t(draw.baseVertex) : draw.vertexStart;
        const uint32_t vOff = uint32_t(vs.k.driverParamsOffsetVec4);
        if (ps.hasVsParams && ps.vsParamsOff == vOff && ps.vsParamsStart == vStart && ps.vsParamsInst == draw.baseInstance) {
            newAddr[gVsParams] = ps.vsParamsAddr;
            newCount[gVsParams] = ps.vsParamsWords;
        } else {
            const uint32_t params[4] = {0, vStart, draw.baseInstance, 0};
            tDrawGroup.clear();
            loadDirect(tDrawGroup, vs, ST6_CONSTANTS, vOff, 1, params, 4);
            if (!allocGroupStream(groups, tDrawGroup, &newAddr[gVsParams], &newCount[gVsParams], why)) return false;
            ps.hasVsParams = true;
            ps.vsParamsOff = vOff;
            ps.vsParamsStart = vStart;
            ps.vsParamsInst = draw.baseInstance;
            ps.vsParamsAddr = newAddr[gVsParams];
            ps.vsParamsWords = newCount[gVsParams];
        }
    }

    // --- RAST (20) ---
    const bool ordered = (fs.fbRead || o.fbReadOrderAll) && o.fbReadOrdered && gmem != nullptr;
    const bool orderedSysmem = fs.fbRead && o.fbReadOrderedSysmem && gmem == nullptr;
    if (o.rast) {
        const uint32_t rastKey = uint32_t(g7) | (draw.cullMode << 1) | (draw.winding << 3) |
                                 (uint32_t(ordered) << 4) | (uint32_t(orderedSysmem) << 5);
        int hitSlot = -1;
        for (int s = 0; s < 2; s++) {
            if (ps.rast[s].valid && ps.rast[s].key == rastKey) { hitSlot = s; break; }
        }
        if (hitSlot >= 0) {
            newAddr[gRast] = ps.rast[hitSlot].addr;
            newCount[gRast] = ps.rast[hitSlot].words;
        } else {
            tDrawGroup.clear();
            emitRastGroupRegs(tDrawGroup, draw, g7, ordered, orderedSysmem);
            if (!allocGroupStream(groups, tDrawGroup, &newAddr[gRast], &newCount[gRast], why)) return false;
            auto& e = ps.rast[ps.rastNext++ & 1u];
            e.valid = true;
            e.key = rastKey;
            e.addr = newAddr[gRast];
            e.words = newCount[gRast];
        }
    }

    // --- VIEWPORT (21) ---
    if (o.viewportScissor) {
        const PassDrawState::ViewportKey vk{vp.x, vp.y, vp.width, vp.height, vp.znear, vp.zfar,
                                            sc.x, sc.y, sc.width, sc.height, W, H};
        int hitSlot = -1;
        for (int s = 0; s < 2; s++) {
            if (ps.viewport[s].valid && sameViewportKey(ps.viewport[s].key, vk)) { hitSlot = s; break; }
        }
        if (hitSlot >= 0) {
            newAddr[gViewport] = ps.viewport[hitSlot].addr;
            newCount[gViewport] = ps.viewport[hitSlot].words;
        } else {
            tDrawGroup.clear();
            emitViewportGroupRegs(tDrawGroup, vp, sc, W, H);
            if (!allocGroupStream(groups, tDrawGroup, &newAddr[gViewport], &newCount[gViewport], why)) return false;
            auto& e = ps.viewport[ps.viewportNext++ & 1u];
            e.valid = true;
            e.key = vk;
            e.addr = newAddr[gViewport];
            e.words = newCount[gViewport];
        }
    }

    // --- ZSA (22) ---
    if (o.blendZsa) {
        const bool hasD = pass.depth != nullptr;
        const bool stencilWrites = st.enabled && (st.front.writeMask != 0 || st.back.writeMask != 0);
        const bool zModeLate = (hasD && (fs.hasKill && (draw.depth.write || stencilWrites))) || (hasD && fs.depthRegid != kRegidNone);
        const PassDrawState::ZsaKey zk{{fui(draw.blendColor[0]), fui(draw.blendColor[1]), fui(draw.blendColor[2]), fui(draw.blendColor[3])},
                                       draw.depth.compare, uint8_t(draw.depth.write), uint8_t(hasD), uint8_t(g7), uint8_t(zModeLate), st};
        int hitSlot = -1;
        for (int s = 0; s < 2; s++) {
            if (ps.zsa[s].valid && sameZsaKey(ps.zsa[s].key, zk)) { hitSlot = s; break; }
        }
        if (hitSlot >= 0) {
            newAddr[gZsa] = ps.zsa[hitSlot].addr;
            newCount[gZsa] = ps.zsa[hitSlot].words;
        } else {
            tDrawGroup.clear();
            emitZsaGroupRegs(tDrawGroup, draw, pass, fs, depthTest, g7);
            if (!allocGroupStream(groups, tDrawGroup, &newAddr[gZsa], &newCount[gZsa], why)) return false;
            auto& e = ps.zsa[ps.zsaNext++ & 1u];
            e.valid = true;
            e.key = zk;
            e.addr = newAddr[gZsa];
            e.words = newCount[gZsa];
        }
    }

    clock.mark(drawprof::kTable);

    // --- framebuffer fetch barrier (when applicable) ---
    const bool barrier = fs.fbRead && o.fbReadBarrier && (!ordered || !afterFetch);
    if (barrier && gmem != nullptr) {
        if (!o.fbReadBarrierLight) stream.waitForIdle();
        event(stream, CACHE_INVALIDATE);
        stream.waitForIdle();
    } else if (barrier && gmem == nullptr) {
        if (o.fbReadSysmemLight && g7) {
            event(stream, PC_CCU_FLUSH_COLOR_TS);
            event(stream, CACHE_INVALIDATE);
            stream.waitForIdle();
        } else {
            uint64_t tsAddr = table != 0 ? table + kTableFbReadFlushAt : 0;
            if (tsAddr == 0) {
                uint8_t* tsCpu = nullptr;
                if (!groups->alloc(64, 64, &tsAddr, &tsCpu, why)) return false;
                std::memset(tsCpu, 0, 4);
            } else if (tableCpu != nullptr) {
                std::memset(tableCpu + kTableFbReadFlushAt, 0, 4);
            }
            stream.waitForIdle();
            eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, tsAddr, kFbReadFlushValue, false);
            waitForWord(stream, tsAddr, kFbReadFlushValue);
            event(stream, CACHE_INVALIDATE);
            stream.waitForIdle();
        }
    }

    // --- A5.4: once-per-pass state (steps 4-8) emitted directly on draw 0 or MRT signature change ---
    uint32_t srgbMask = 0;
    for (uint32_t i = 0; i < numRt; i++) {
        if (((activeColorMask >> i) & 1) == 0) continue;
        const Attachment a = attachmentOf(pass, i);
        if (a.texture != nullptr && a.texture->info().srgb) srgbMask |= 1u << i;
    }
    const uint64_t passSig = uint64_t(o.zsNone) | uint64_t(o.mrt) << 1 | uint64_t(o.msaaOff) << 2 |
                             uint64_t(o.renderCntl) << 3 | uint64_t(o.renderCntlZero) << 4 | uint64_t(o.lrzOff) << 5 |
                             uint64_t(g7) << 6 | uint64_t(gmem != nullptr) << 7 | uint64_t(numRt) << 8 |
                             uint64_t(srgbMask) << 16 | uint64_t(samples) << 24;
    if (!ps.passStateEmitted || ps.passStateSig != passSig) {
        MrtWords mrts[kMaxColorOutputs] = {};
        for (uint32_t i = 0; i < numRt; i++) {
            const Attachment a = attachmentOf(pass, i);
            const Texture* named = a.texture != nullptr ? a.texture : firstAtt != pass.depth ? firstAtt : nullptr;
            if (named == nullptr) {
                const FormatInfo& rgba = *formatInfo(PixelFormat::kRGBA8Unorm);
                const Texture& d = *pass.depth;
                mrts[i] = MrtWords{rbMrtBufInfo(rgba.fmt6, TILE6_LINEAR, rgba.swap), rbMrtPitch(uint32_t(d.bytesPerRow())),
                                   rbMrtArrayPitch(uint32_t(d.buffer()->length())), uint32_t(d.gpuAddress()),
                                   uint32_t(d.gpuAddress() >> 32), 0, spFsMrtReg(rgba.fmt6, false, false), false};
                continue;
            }
            mrts[i] = a.texture != nullptr ? mrtWords(*named, a.level, a.slice)
                                           : mrtWords(*named, named == attachmentOf(pass, 0).texture ? attachmentOf(pass, 0).level : 0,
                                                      named == attachmentOf(pass, 0).texture ? attachmentOf(pass, 0).slice : 0);
            if (gmem != nullptr && a.texture != nullptr) mrts[i].baseGmem = gmem->base[i];
        }
        emitPassStateSteps(stream, pass, mrts, numRt, samples, srgbMask, g7, gmem, o);
        ps.passStateEmitted = true;
        ps.passStateSig = passSig;
    }

    // --- CP_SET_DRAW_STATE: changed / invalidated / newly disabled groups in ascending ID order ---
    const bool forceDirty = groups->dirtyAll || gDrawState == 2;
    const bool needGroup0 = newCount[gCfg] != 0 &&
                            (forceDirty || !ps.groups[gCfg].enabled || ps.groups[gCfg].addr != newAddr[gCfg] ||
                             ps.groups[gCfg].count != newCount[gCfg]);
    uint32_t ds[3 * PassDrawState::kNumGroups];
    uint32_t k = 0;
    for (uint32_t idx = 0; idx < PassDrawState::kNumGroups; idx++) {
        auto& cur = ps.groups[idx];
        const uint32_t id = kAllGroupIds[idx];
        const uint32_t cnt = newCount[idx];
        const uint64_t addr = newAddr[idx];
        if (cnt == 0) {
            if (forceDirty || cur.enabled) {
                ds[k++] = setDrawState0(0, CP_SET_DRAW_STATE__0_DISABLE, id);
                ds[k++] = 0;
                ds[k++] = 0;
            }
            cur.enabled = false;
            cur.addr = 0;
            cur.count = 0;
        } else {
            const bool hlsqReload = needGroup0 && kIsHlsqGroup[idx];
            const bool needEmit = forceDirty || !cur.enabled || cur.addr != addr || cur.count != cnt || hlsqReload;
            if (needEmit) {
                const bool dirtyBit = forceDirty || hlsqReload;
                ds[k++] = setDrawState0(cnt, kAllModes | (dirtyBit ? CP_SET_DRAW_STATE__0_DIRTY : 0u), id);
                ds[k++] = uint32_t(addr);
                ds[k++] = uint32_t(addr >> 32);
            }
            cur.enabled = true;
            cur.addr = addr;
            cur.count = cnt;
        }
    }
    if (k != 0) stream.packet(CP_SET_DRAW_STATE, ds, k);

    // --- Direct register writes (ONLY when changed) ---
    if (o.vfd) {
        const uint32_t idxOff = draw.indexBuffer != nullptr ? uint32_t(draw.baseVertex) : draw.vertexStart;
        const uint32_t instOff = draw.baseInstance;
        if (!ps.indexOffsetSet || ps.indexOffset != idxOff || ps.instanceOffset != instOff) {
            regs(stream, REG_A6XX_VFD_INDEX_OFFSET, {idxOff, instOff});
            ps.indexOffsetSet = !indirect;
            ps.indexOffset = idxOff;
            ps.instanceOffset = instOff;
        } else if (indirect) {
            ps.indexOffsetSet = false;
        }
        const uint32_t rst = draw.indexBuffer != nullptr && draw.indexType == 0 ? 0xffffu : 0xffffffffu;
        if (!ps.restartSet || ps.restartIndex != rst) {
            reg(stream, REG_A6XX_PC_RESTART_INDEX, rst);
            ps.restartSet = true;
            ps.restartIndex = rst;
        }
    }
    if (o.rast) {
        const uint32_t pcPrim0 = draw.indexBuffer != nullptr ? A6XX_PC_PRIMITIVE_CNTL_0_PRIMITIVE_RESTART : 0u;
        if (!ps.primCntlSet || ps.primCntl0 != pcPrim0) {
            reg(stream, REG_A6XX_PC_PRIMITIVE_CNTL_0, pcPrim0);
            if (g7) gen7::raw(stream, 0x9109, pcPrim0);
            ps.primCntlSet = true;
            ps.primCntl0 = pcPrim0;
        }
    }

    crumb(stream, kTraceState);
    const bool counting = draw.visibilityMode != 0;
    uint64_t snapshots = table != 0 ? table + kTableVisibilityAt : 0;
    uint64_t result = 0;
    if (counting) {
        if (snapshots == 0) {
            uint8_t* visCpu = nullptr;
            if (!groups->alloc(64, 64, &snapshots, &visCpu, why)) return false;
            std::memset(visCpu, 0, 32);
        }
        result = draw.visibility->gpuAddress() + draw.visibilityOffset;
        if (draw.visibilityReset) {
            uint32_t w[4] = {uint32_t(result), uint32_t(result >> 32), 0, 0};
            stream.packet(pm4::kMemWrite, w, 4);
        }
        reg(stream, REG_A6XX_RB_SAMPLE_COUNT_CONTROL, A6XX_RB_SAMPLE_COUNT_CONTROL_COPY);
        reg64(stream, REG_A6XX_RB_SAMPLE_COUNT_ADDR, snapshots);
        event(stream, ZPASS_DONE);
        if (stream.gen7()) event(stream, PC_CCU_FLUSH_DEPTH_TS);
    }
    if (indirect) {
        const uint64_t args = draw.indirect->gpuAddress() + draw.indirectOffset;
        const uint32_t dstOff = vs.k.driverParamsOffsetVec4 > 0 ? uint32_t(vs.k.driverParamsOffsetVec4) : 0;
        if (draw.indexBuffer != nullptr) {
            const uint64_t base = draw.indexBuffer->gpuAddress() + draw.indexOffset;
            uint32_t w[9] = {drawIndxOffset0(prim, DI_SRC_SEL_DMA, o.visCullUse ? USE_VISIBILITY : IGNORE_VISIBILITY) |
                                 CP_DRAW_INDX_OFFSET_0_INDEX_SIZE(draw.indexType == 0 ? INDEX4_SIZE_16_BIT : INDEX4_SIZE_32_BIT),
                             drawIndirectMulti1(INDIRECT_OP_INDEXED, dstOff), 1, uint32_t(base), uint32_t(base >> 32),
                             uint32_t(maxIndices), uint32_t(args), uint32_t(args >> 32), 20};
            stream.packet(CP_DRAW_INDIRECT_MULTI, w, 9);
        } else {
            uint32_t w[6] = {drawIndxOffset0(prim, DI_SRC_SEL_AUTO_INDEX, o.visCullUse ? USE_VISIBILITY : IGNORE_VISIBILITY),
                             drawIndirectMulti1(INDIRECT_OP_NORMAL, dstOff), 1, uint32_t(args), uint32_t(args >> 32), 16};
            stream.packet(CP_DRAW_INDIRECT_MULTI, w, 6);
        }
    } else if (draw.indexBuffer != nullptr) {
        const uint64_t base = draw.indexBuffer->gpuAddress() + draw.indexOffset;
        uint32_t w[7] = {drawIndxOffset0(prim, DI_SRC_SEL_DMA, o.visCullUse ? USE_VISIBILITY : IGNORE_VISIBILITY) |
                             CP_DRAW_INDX_OFFSET_0_INDEX_SIZE(draw.indexType == 0 ? INDEX4_SIZE_16_BIT : INDEX4_SIZE_32_BIT),
                         draw.instanceCount, draw.vertexCount, 0, uint32_t(base), uint32_t(base >> 32), uint32_t(maxIndices)};
        stream.packet(CP_DRAW_INDX_OFFSET, w, 7);
    } else {
        uint32_t w[3] = {drawIndxOffset0(prim, DI_SRC_SEL_AUTO_INDEX, o.visCullUse ? USE_VISIBILITY : IGNORE_VISIBILITY),
                         draw.instanceCount, draw.vertexCount};
        stream.packet(CP_DRAW_INDX_OFFSET, w, 3);
    }
    crumb(stream, kTraceDrawn);
    if (counting) {
        const uint64_t end = snapshots + kVisibilityEndAt;
        uint32_t ones[4] = {uint32_t(end), uint32_t(end >> 32), ~0u, ~0u};
        stream.packet(pm4::kMemWrite, ones, 4);
        stream.packet(pm4::kWaitMemWrites, nullptr, 0);
        reg(stream, REG_A6XX_RB_SAMPLE_COUNT_CONTROL, A6XX_RB_SAMPLE_COUNT_CONTROL_COPY);
        reg64(stream, REG_A6XX_RB_SAMPLE_COUNT_ADDR, end);
        event(stream, ZPASS_DONE);
        if (stream.gen7()) event(stream, PC_CCU_FLUSH_DEPTH_TS);
        waitForWordNot(stream, end, ~0u);
        uint32_t w[9] = {CP_MEM_TO_MEM_0_DOUBLE | CP_MEM_TO_MEM_0_NEG_C, uint32_t(result), uint32_t(result >> 32),
                         uint32_t(result), uint32_t(result >> 32), uint32_t(end), uint32_t(end >> 32),
                         uint32_t(snapshots), uint32_t(snapshots >> 32)};
        stream.packet(CP_MEM_TO_MEM, w, 9);
        stream.packet(pm4::kWaitMemWrites, nullptr, 0);
    }
    clock.mark(drawprof::kEmit);
    return true;
}

}  // namespace

void setStateMemo(bool on) {
    gStateMemo = on;
    tPass.key.clear();
}

void setDrawState(uint32_t mode) { gDrawState = mode; }
uint32_t drawState() { return gDrawState; }

namespace {
// A draw, either WHOLE (its own pass: the batch start, the pass begin, the clears, the draw, the tail) or inside a pass
// encodeBegin opened (the draw's state and the draw alone: TABLE is then the draw's own, holding only its descriptors;
// the pass's table, which the batch start pointed the border colours at and the tail writes, is the pass's)
bool encodeDraw(pm4::Stream& stream, const Program& program, const RenderPass& pass, const Draw& draw, const Bindings& vsBindings,
                const Bindings& fsBindings, uint64_t vsProgram, uint64_t fsProgram, uint64_t table, uint8_t* tableCpu, std::string* why,
                const Options& o, bool whole, const GmemPlan* gmem = nullptr, bool afterFetch = false, StateGroups* groups = nullptr) {
    if (!whole && groups != nullptr && program.memo != nullptr && staticInfoOf(program).stagesValid) {
        return emitGroupedDraw(stream, program, staticInfoOf(program), pass, draw, vsBindings, fsBindings,
                               vsProgram, fsProgram, table, tableCpu, why, o, gmem, afterFetch, groups);
    }
    // If groups is set with table==0 (e.g., program.memo == nullptr fallback), lazily allocate an 8 KiB table once.
    uint8_t* ownedTableCpu = nullptr;
    if (table == 0 && groups != nullptr) {
        if (!groups->alloc(render::kTableBytes, 256, &table, &ownedTableCpu, why)) return false;
        tableCpu = ownedTableCpu;
        tableStart(tableCpu);
    }
    // The A730's draws: the state freedreno writes for FD730, in sysmem or in a tile (encodeGmem's A7XX branch, from
    // freedreno's FD730 GMEM stream: device-info/2026-11-28-a730-gmem)
    drawprof::Clock clock;
    if (drawprof::inDual) clock.last = 0;
    if (tDrawGroup.chipId() != stream.chipId()) tDrawGroup = pm4::Stream(stream.chipId());
    const bool g7 = stream.gen7();
    const Stage& vs = program.vs;
    // A [[color(n)]] the pass has no attachment n for is written nowhere: Metal leaves that pipeline slot's format Invalid
    // and discards the output (CoreAnimation's fixed_frag_lph_cpf writes three into passes of one). The stage is drawn
    // as if it did not write it -- no register for the slot, RB_MRT_CONTROL 0 -- which is the slot nothing writes.
    Stage fsDrawn = program.fs;
    // (a dual-source stage's second colour is the blend's second source, not attachment 1's: it is kept)
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if (i == 1 && program.fs.dualSrcBlend) continue;
        if (fsDrawn.colorRegid[i] != kRegidNone && attachmentOf(pass, i).texture == nullptr) fsDrawn.colorRegid[i] = kRegidNone;
    }
    const Stage& fs = fsDrawn;
    // --- the two stages ---
    if (vs.kind != kStageVertex) {
        return refuse(why, std::string(stageName(vs)) + " is not a vertex stage");
    }
    if (fs.kind != kStageFragment) {
        return refuse(why, std::string(stageName(fs)) + " is not a fragment stage");
    }
    if (!checkStage(vs, why) || !checkStage(fs, why)) {
        return false;
    }
    // each stage's pushed constant ranges out of its own [[buffer(n)]] table (Metal's setVertexBuffer / setFragmentBuffer)
    // (this thread's, emptied a draw: made anew they were allocations a draw, DRAW-STATE-PLAN.md A2; encodeDraw does not
    // come back in here before it returns)
    static thread_local std::vector<PushedRange> tVsRanges, tFsRanges;
    static thread_local std::vector<uint32_t> tRangeWords;
    std::vector<PushedRange> ownVs, ownFs;
    std::vector<uint32_t> ownRangeWords;
    std::vector<PushedRange>& vsRanges = bindingsOnce() ? tVsRanges : ownVs;
    std::vector<PushedRange>& fsRanges = bindingsOnce() ? tFsRanges : ownFs;
    std::vector<uint32_t>& rangeWords = bindingsOnce() ? tRangeWords : ownRangeWords;
    vsRanges.clear();
    fsRanges.clear();
    rangeWords.clear();
    if (!pushedRanges(vs, vsBindings, &vsRanges, &rangeWords, why) || !pushedRanges(fs, fsBindings, &fsRanges, &rangeWords, why)) {
        return false;
    }
    uint32_t copyAt = kConstCopyAt;   // (past the copies: where a draw's group goes when it fits, DRAW-STATE-PLAN.md A1)
    if (!placeCopies(&vsRanges, &rangeWords, &copyAt, vs, why) || !placeCopies(&fsRanges, &rangeWords, &copyAt, fs, why)) return false;
    if (vs.k.constlen + fs.k.constlen > kMaxConstPipeline) {
        // ir3_compiler.c:185-188 max_const_pipeline = 512 vec4 for gen 6; ir3_trim_constlen (tu_pipeline.cc:2207) trims
        // a pipeline over it, here the sum is refused instead
        return refuse(why, "the two stages need " + n(vs.k.constlen + fs.k.constlen) + " vec4 of constants together (" + n(vs.k.constlen) + " + " +
                               n(fs.k.constlen) + "): the pipeline has " + n(kMaxConstPipeline) + " (ir3_compiler.c max_const_pipeline)");
    }
    // the VS's [[stage_in]] attributes through the pipeline's vertex descriptor and the VS's own [[buffer(n)]] table
    VertexFetch fetch;
    if (!vertexFetch(vs, program.vertexDescriptor, draw, vsBindings, &fetch, why)) {
        return false;
    }

    if (vs.clipMask != 0 || vs.cullMask != 0) {
        return refuse(why, std::string(stageName(vs)) + " writes clip or cull distances: not served");
    }
    if (vs.writesLayer || vs.writesViewport) {
        return refuse(why, std::string(stageName(vs)) + " writes a layer or viewport index: not served");
    }
    // Up to eight colour outputs, with gaps: CoreAnimation's fixed_frag_lph_cph writes [[color(fc_dest_index)]] alone --
    // [[color(1)]] beside an attachment 0 it reads through framebuffer fetch. A slot below the highest that the FS does
    // not write is an RB_MRT entry with nothing to write (no register, no components, no write mask), as turnip leaves
    // an attachment a subpass does not write; each slot it writes goes into an attachment of its own.
    // A stage that writes no colour at all is CoreAnimation's path_edges_fragment, run for the stencil it leaves: it is
    // drawn as one slot nothing is written to, the same entry a gap gets, so attachment 0 keeps what it holds.
    if (fs.numColorOutputs > kMaxColorOutputs) {
        return refuse(why, std::string(stageName(fs)) + " writes " + n(fs.numColorOutputs) + " colour output(s): 8 at most are served");
    }
    // (a stage that writes depth, [[depth(any)]]: its register is the depth the test and the attachment take -- LATE_Z,
    // as the depth is known only after the stage has run -- and with no depth attachment it is written nowhere, as
    // Metal drops it; Resident Evil 4's CopyDepthPS and its shadow passes write it)
    if (fs.stencilRefRegid != kRegidNone || fs.writesStencilref) {
        return refuse(why, std::string(stageName(fs)) + " writes a stencil reference: no stencil attachment is served");
    }
    if (fs.sampleMaskRegid != kRegidNone || fs.writesSmask) {
        return refuse(why, std::string(stageName(fs)) + " writes a sample mask: no multisampling is served");
    }
    if (fs.sampleIdRegid != kRegidNone || fs.sampleMaskInRegid != kRegidNone) {
        return refuse(why, std::string(stageName(fs)) + " reads the sample id or the sample mask: no multisampling is served");
    }
    if (validReg(fs.ijRegid[IJ_PERSP_SAMPLE]) || validReg(fs.ijRegid[IJ_PERSP_CENTROID]) || validReg(fs.ijRegid[IJ_LINEAR_SAMPLE]) ||
        validReg(fs.ijRegid[IJ_LINEAR_CENTROID])) {
        return refuse(why, std::string(stageName(fs)) + " reads centroid or per-sample barycentrics: no multisampling is served");
    }
    if (fs.perSamp) {
        return refuse(why, std::string(stageName(fs)) + " runs per sample: no multisampling is served");
    }
    // (a dual-source stage, [[color(0), index(1)]]: ir3 gives its second colour FRAG_RESULT_DATA1, which is not an
    // attachment but the blend's second source -- one target, two output registers, DUAL_COLOR_IN_ENABLE in the four
    // places tu6_emit_fs_outputs and tu6_emit_blend set it)
    if (fs.readsPrimid) {
        return refuse(why, std::string(stageName(fs)) + " reads the primitive id: not served");
    }
    // private memory: a stage that wants it gets the queue's, laid out at least as large and in the same layout
    for (const auto& [s, b] : {std::pair<const Stage*, const Bindings*>{&vs, &vsBindings}, {&fs, &fsBindings}}) {
        if (s->k.pvtmemSize == 0) continue;
        const PrivateMemory& pm = b->privateMemory;
        if (pm.address == 0) {
            return refuse(why, std::string(stageName(*s)) + " wants " + n(s->k.pvtmemSize) + " bytes of private memory a fiber and none is bound");
        }
        if (pm.perFiber < s->k.pvtmemSize || pm.perWave != s->k.pvtmemPerWave || pm.address % 32 != 0) {
            return refuse(why, std::string(stageName(*s)) + " wants " + n(s->k.pvtmemSize) + " bytes a fiber" + (s->k.pvtmemPerWave ? " laid out a wave" : "") +
                                   ": the private memory bound has " + n(pm.perFiber) + (pm.perWave ? " laid out a wave" : "") + " at " + n(pm.address));
        }
    }
    // --- the target ---
    if (!checkTarget(pass, why)) {
        return false;
    }
    // a pipeline's rasterSampleCount other than the attachments' is drawn at the attachments' count: Metal's API
    // validation names the mismatch, but validation is off in a shipping app, and an Apple GPU then draws -- SiriUICore
    // builds its orb's pipelines at 1 sample and draws them into a 4-sample target. Nothing a stage was compiled into
    // depends on the count (the MSAA state is the attachments', below), so the attachments' is the one taken.
    const uint32_t samples = firstAttachment(pass)->samples();
    const bool dual = fs.dualSrcBlend != 0;
    const uint32_t numRt = dual ? 1u : std::max<uint32_t>(fs.numColorOutputs, 1);   // the attachments drawn into
    const uint32_t numOut = dual ? 2u : numRt;                                      // the registers the stage hands the RB
    for (uint32_t i = 0; i < numRt; i++) {
        const Texture* t = attachmentOf(pass, i).texture;
        if (fs.colorRegid[i] == kRegidNone) continue;   // (a slot nothing is written to: no attachment needed)
        if (t == nullptr) {
            return refuse(why, std::string(stageName(fs)) + " writes [[color(" + n(i) + ")]] and the pass has no colour attachment " + n(i));
        }
        // the FS's colour class against the format's: floats into a unorm/float format, integers into a Uint one (the
        // hardware converts the raw register as the format says, so a mismatch is garbage on the phone, not an error).
        // The class rides in StageOutput::pad of each FRAG_RESULT_DATA0 + i entry, as compiler.cpp's fillStage and the
        // fixture writer put it there (linkProgram reads attachment 0's the same way)
        uint8_t fsClass = kElemFloat;
        for (uint32_t k = 0; k < fs.numOutputs && k < kMaxStageOutputs; k++) {
            if (fs.outputs[k].slot == kFragResultData0 + i) fsClass = fs.outputs[k].pad;
        }
        const FormatInfo& f = t->info();
        uint8_t formatClass = f.element == kElemFloat ? kElemFloat : kElemUint;
        if ((fsClass == kElemFloat) != (formatClass == kElemFloat)) {
            return refuse(why, std::string(stageName(fs)) + " returns " + (fsClass == kElemFloat ? "floats" : "integers") + " into " + f.name +
                                   (i != 0 ? " (colour attachment " + n(i) + ")" : std::string()) + ", which holds " +
                                   (formatClass == kElemFloat ? "floats" : "integers"));
        }
    }
    ClearWords clears[kMaxColorOutputs];
    if (whole && !clearsOf(pass, clears, why)) {
        return false;
    }
    BlendWords blends[kMaxColorOutputs] = {};
    uint32_t blendMask = 0;
    for (uint32_t i = 0; i < numRt; i++) {
        if (fs.colorRegid[i] == kRegidNone) continue;   // RB_MRT_CONTROL 0: no components written, no blend
        const ColorBlend& cb = i == 0 ? program.blend : program.moreBlend[i - 1];
        if (cb.enabled && !dual) {
            // a second source colour asked of a stage that writes none: nothing for the factor to read
            const uint32_t factors[4] = {cb.srcRgb, cb.dstRgb, cb.srcAlpha, cb.dstAlpha};
            static const char* const kWhich[4] = {"source RGB", "destination RGB", "source alpha", "destination alpha"};
            for (int f = 0; f < 4; f++) {
                if (factors[f] >= 15 && factors[f] <= 18) {
                    return refuse(why, std::string("the ") + kWhich[f] + " blend factor " + n(factors[f]) + " reads a second source colour, and " +
                                           stageName(fs) + " writes none ([[color(0), index(1)]])");
                }
            }
        }
        if (!blendWords(cb, attachmentOf(pass, i).texture->info(), &blends[i], why)) {
            return i == 0 ? false : refuse(why, "colour attachment " + n(i) + ": " + *why);
        }
        if (blends[i].enabled) blendMask |= 1u << i;
    }
    StageTextures vsTex, fsTex;
    if (!stageTextures(vs, vsBindings, pass, &vsTex, why, gmem) || !stageTextures(fs, fsBindings, pass, &fsTex, why, gmem)) {
        return false;
    }
    static thread_local std::vector<uint32_t> tVsUbos, tFsUbos;
    std::vector<uint32_t> ownVsUbos, ownFsUbos;
    std::vector<uint32_t>& vsUbos = bindingsOnce() ? tVsUbos : ownVsUbos;
    std::vector<uint32_t>& fsUbos = bindingsOnce() ? tFsUbos : ownFsUbos;
    if (!uboDescriptors(vs, vsBindings, vsProgram, &vsUbos, why) || !uboDescriptors(fs, fsBindings, fsProgram, &fsUbos, why)) {
        return false;
    }
    GfxIbos ibos;
    if (!gfxIbos(vs, vsBindings, fs, fsBindings, program.fsIboBase, table, &ibos, why)) {
        return false;
    }
    for (int i = 0; i < 4; i++) {
        if (!std::isfinite(draw.blendColor[i])) {
            return refuse(why, "a blend colour with a non-finite channel (channel " + n(uint32_t(i)) + ")");
        }
    }
    // the depth test is on when it can change anything: a compare other than Always, or a write (turnip's test_enable)
    if (draw.depth.compare > 7) {
        return refuse(why, "depth compare function " + n(draw.depth.compare) + ": MTLCompareFunction runs Never 0 to Always 7");
    }
    const bool depthTest = draw.depth.compare != 7 || draw.depth.write;
    const StencilState& st = draw.stencil;
    if (st.enabled && pass.stencil == nullptr) {
        return refuse(why, "a stencil test with no stencil attachment");
    }
    for (const StencilFace* f : {&st.front, &st.back}) {
        if (st.enabled && (f->compare > 7 || f->stencilFail > 7 || f->depthFail > 7 || f->pass > 7)) {
            return refuse(why, "a stencil face of compare " + n(f->compare) + " and operations " + n(f->stencilFail) + " / " + n(f->depthFail) + " / " + n(f->pass) +
                                   ": MTLCompareFunction and MTLStencilOperation run 0 to 7");
        }
    }
    // A depth test on a pass with no depth attachment is not run, as in Metal (and Vulkan): there is nothing to test
    // against, every fragment passes and nothing is written -- RB_DEPTH_CNTL 0 and EARLY_Z below, as for no test.
    // VectorKit (Maps) sets its depth/stencil states on passes it gives no depth buffer on this GPU, and every draw of
    // its map was refused.
    // --- the draw ---
    pc_di_primtype prim = DI_PT_TRILIST;
    switch (draw.primitive) {
    case Primitive::kTriangle: prim = DI_PT_TRILIST; break;
    case Primitive::kTriangleStrip: prim = DI_PT_TRISTRIP; break;
    // lines are one pixel wide in Metal: GRAS_SU_CNTL's LINEHALFWIDTH is already 2 quarters (a6xx.hpp: grasSuCntl) and
    // its LINE_MODE RECTANGULAR, turnip's for Vulkan's default lines (tu6_emit_rast)
    case Primitive::kLine: prim = DI_PT_LINELIST; break;
    case Primitive::kLineStrip: prim = DI_PT_LINESTRIP; break;
    // a point is as large as the VS's [[point_size]] (linked after the position, PC_VS_OUT_CNTL.PSIZE), else the
    // GRAS_SU_POINT_SIZE of 1 the rasterizer state writes; Metal leaves a point with no size undefined
    case Primitive::kPoint: prim = DI_PT_POINTLIST; break;
    default:
        return refuse(why, "primitive " + n(uint32_t(draw.primitive)) + ": MTLPrimitiveType is Point (0), Line (1), LineStrip (2), Triangle (3) or TriangleStrip (4)");
    }
    const bool indirect = draw.indirect != nullptr;
    if (indirect) {
        const uint64_t words = draw.indexBuffer != nullptr ? 5 : 4;
        if (draw.indirectOffset % 4 != 0 || draw.indirectOffset > draw.indirect->length() ||
            4 * words > draw.indirect->length() - draw.indirectOffset) {
            return refuse(why, "an indirect draw's arguments at " + n(draw.indirectOffset) + " of a " + n(draw.indirect->length()) + "-byte buffer: " + n(words) +
                                   " words inside it, at a multiple of 4");
        }
        // CP_DRAW_INDIRECT_MULTI writes the draw's own params (draw id, vertex offset, first instance) at DST_OFF, and a
        // DST_OFF of 0 is its "none" (tu_cmd_buffer.cc:6119): a VS reading them from vec4 0 cannot be given them
        if (vs.k.driverParamsOffsetVec4 == 0) {
            return refuse(why, std::string(stageName(vs)) + " reads its base vertex and instance from c0, which an indirect draw cannot write (DST_OFF 0 is none)");
        }
    } else if (draw.vertexCount == 0) {
        return refuse(why, "a draw of 0 vertices");
    } else if (draw.instanceCount == 0) {
        return refuse(why, "a draw of 0 instances");
    }
    if (draw.visibilityMode > 2) {
        return refuse(why, "visibility result mode " + n(draw.visibilityMode) + ": MTLVisibilityResultMode is Disabled (0), Boolean (1) or Counting (2)");
    }
    if (draw.visibilityMode != 0) {
        if (draw.visibility == nullptr) {
            return refuse(why, "a visibility result mode and no visibility result buffer in the pass");
        }
        if (draw.visibilityOffset % 8 != 0 || draw.visibilityOffset > draw.visibility->length() ||
            8 > draw.visibility->length() - draw.visibilityOffset) {
            return refuse(why, "a visibility result at offset " + n(draw.visibilityOffset) + ": a multiple of 8 with its 8 bytes inside the " +
                                   n(draw.visibility->length()) + "-byte buffer");
        }
    }
    uint32_t indexSize = 0;
    uint64_t maxIndices = 0;
    if (draw.indexBuffer != nullptr) {
        if (draw.indexType > 1) {
            return refuse(why, "index type " + n(draw.indexType) + ": MTLIndexType is UInt16 (0) or UInt32 (1)");
        }
        indexSize = draw.indexType == 0 ? 2 : 4;
        if (draw.indexOffset % indexSize != 0 || draw.indexOffset > draw.indexBuffer->length()) {
            return refuse(why, "an index buffer offset of " + n(draw.indexOffset) + ": a multiple of the index size (" + n(indexSize) + ") inside the buffer");
        }
        maxIndices = (draw.indexBuffer->length() - draw.indexOffset) / indexSize;
        if (!indirect && draw.vertexCount > maxIndices) {
            return refuse(why, "a draw of " + n(draw.vertexCount) + " indices from an index buffer holding " + n(maxIndices) + " past its offset");
        }
        if (draw.baseVertex < 0) {
            return refuse(why, "a base vertex of " + std::to_string(draw.baseVertex) + ": a negative one is not served (VFD_INDEX_OFFSET is added unsigned)");
        }
        if (maxIndices > 0xffffffffull) maxIndices = 0xffffffffull;
    }
    if (draw.cullMode > 2 || draw.winding > 1) {
        return refuse(why, "cull mode " + n(draw.cullMode) + ", winding " + n(draw.winding) + ": MTLCullMode is 0 to 2, MTLWinding 0 or 1");
    }
    const auto [W, H] = windowOf(pass);
    const Viewport& vp = draw.viewport;
    if (!finite(vp.x) || !finite(vp.y) || !finite(vp.width) || !finite(vp.height) || !finite(vp.znear) || !finite(vp.zfar)) {
        return refuse(why, "a viewport with a non-finite value");
    }
    if (!(vp.width > 0.0) || !(vp.height > 0.0)) {
        return refuse(why, "a viewport of " + n(uint64_t(std::max(vp.width, 0.0))) + " x " + n(uint64_t(std::max(vp.height, 0.0))) + " pixels: both sides must be positive");
    }
    // A viewport may reach past the target, as Metal's may (sokol's sgl sample draws through a 406 x 406 one into a 375 x
    // 812 drawable): what falls outside is clipped by the viewport scissor, which step 16 clamps to the window. One that
    // covers no pixel of the window at all would need an empty scissor, which inclusive corners cannot say: refused.
    if (vp.x >= double(W) || vp.y >= double(H) || vp.x + vp.width <= 0.0 || vp.y + vp.height <= 0.0) {
        return refuse(why, "viewport (" + std::to_string(vp.x) + ", " + std::to_string(vp.y) + ", " + std::to_string(vp.width) + ", " + std::to_string(vp.height) +
                               ") covers no pixel of the " + n(W) + " x " + n(H) + " target");
    }
    Scissor sc = draw.scissor;
    if (sc.width == 0) {
        sc = Scissor{0, 0, W, H};   // render.hpp: width 0 is the whole target
    } else if (sc.height == 0) {
        return refuse(why, "a scissor of " + n(sc.width) + " x 0 pixels: an empty scissor draws nothing (width 0 means the whole target)");
    } else if (uint64_t(sc.x) + sc.width > W || uint64_t(sc.y) + sc.height > H) {
        return refuse(why, "scissor (" + n(sc.x) + ", " + n(sc.y) + ", " + n(sc.width) + ", " + n(sc.height) + ") lies outside the " + n(W) + " x " + n(H) + " target");
    }
    // --- the link: ir3_link_shaders over the two stages' tables (src/link.cpp), recomputed here so that a hand-built
    // Program needs none and the one linkProgram stored cannot disagree with the registers
    // (the pipeline's memo: the link made once, and steps 12-14's words once their inputs are known; the variant is what
    // they read beyond the two stages -- which colour slots are drawn, the depth attachment, the chip, the step flags)
    ProgramMemo::Entry* memo = nullptr;
    bool memoHit = false;   // (its words written by an earlier draw: read from here on without the lock)
    uint32_t variant = 0;
    if (gStateMemo && program.memo != nullptr) {
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) variant |= attachmentOf(pass, i).texture != nullptr ? 1u << i : 0u;
        variant |= (pass.depth != nullptr ? 1u : 0u) << 8 | (g7 ? 1u : 0u) << 9 | (o.vpc ? 1u : 0u) << 10 | (o.fsInputs ? 1u : 0u) << 11 |
                   (o.fsOutputs ? 1u : 0u) << 12;
        std::lock_guard<std::mutex> g(program.memo->lock);
        for (auto& e : program.memo->entries) {
            if (e->variant == variant) {
                memo = e.get();
                memoHit = e->hasWords;
                break;
            }
        }
    }
    Linkage link{};
    if (memo != nullptr) {
        link = memo->link;   // (written once, before the entry was listed)
    } else {
        if (!render::link(vs, fs, &link, why)) {
            return false;
        }
        if (gStateMemo && program.memo != nullptr) {
            std::lock_guard<std::mutex> g(program.memo->lock);
            // (a bound, not an eviction policy: a program draws into a few kinds of pass)
            if (program.memo->entries.size() < 64) {
                program.memo->entries.push_back(std::make_unique<ProgramMemo::Entry>(ProgramMemo::Entry{variant, link, {}, false}));
                memo = program.memo->entries.back().get();
            }
        }
    }
    if (link.cnt == 0 || link.cnt > kMaxStageOutputs || link.positionLoc == kLocNone || link.maxLoc == 0) {
        return refuse(why, "the link of " + std::string(stageName(vs)) + " and " + stageName(fs) + " has no position entry");
    }
    // --- the pipeline's draw-state groups (StateGroups): found by everything their words read beyond the two stages,
    // or made at this draw (BUILD: the pipeline's steps written into tPipe, put in memory at the end). With groups the
    // memo's words for steps 12-14 are not used: those steps are the VPC and FS groups' words.
    const bool grouped = groups != nullptr && program.memo != nullptr;
    if (groups != nullptr) groups->grouped = grouped;
    if (grouped) memoHit = false;
    uint64_t pipeAddress[ProgramMemo::kPipelineGroups] = {};
    uint32_t pipeCount[ProgramMemo::kPipelineGroups] = {};
    std::shared_ptr<Buffer> pipeHolder;   // (copied out under the lock: a set may be replaced once the lock is let go)
    bool build = false;
    if (grouped) {
        std::vector<uint32_t>& key = tPipeKey;
        key.clear();
        key.push_back(uint32_t(groups->domain));
        key.push_back(uint32_t(groups->domain >> 32));
        uint32_t attached = 0;
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) attached |= attachmentOf(pass, i).texture != nullptr ? 1u << i : 0u;
        key.push_back(attached | (pass.depth != nullptr ? 1u : 0u) << 8 | (g7 ? 1u : 0u) << 9 | (dual ? 1u : 0u) << 10 | numRt << 12 | blendMask << 16);
        key.push_back(uint32_t(o.programConfig) | uint32_t(o.programVs) << 1 | uint32_t(o.programFs) << 2 | uint32_t(o.vfd) << 3 | uint32_t(o.vpc) << 4 |
                      uint32_t(o.fsInputs) << 5 | uint32_t(o.fsOutputs) << 6 | uint32_t(o.blendZsa) << 7);
        key.push_back(ibos.count);
        for (uint64_t a : {vsProgram, fsProgram}) {
            key.push_back(uint32_t(a));
            key.push_back(uint32_t(a >> 32));
        }
        for (const auto& [s, b] : {std::pair<const Stage*, const Bindings*>{&vs, &vsBindings}, {&fs, &fsBindings}}) {
            const PrivateMemory pm = s->k.pvtmemSize != 0 ? b->privateMemory : PrivateMemory{};
            key.insert(key.end(), {uint32_t(pm.address), uint32_t(pm.address >> 32), pm.perFiber, pm.perSp, uint32_t(pm.perWave)});
        }
        for (uint32_t i = 0; i < numRt; i++) key.insert(key.end(), {blends[i].mrtControl, blends[i].mrtBlendControl});
        key.push_back(fetch.count);
        for (uint32_t loc = 0; loc < fetch.count; loc++) key.insert(key.end(), {fetch.decode[loc], fetch.stepRate[loc], fetch.dest[loc]});
        build = true;
        {
            std::lock_guard<std::mutex> g(program.memo->lock);
            for (auto& s : program.memo->groupSets) {
                if (s->key == key) {
                    // (its memory let go by the queue -- the queue gone, or its blocks past their bound -- it is made again)
                    pipeHolder = s->holder.lock();
                    if (pipeHolder == nullptr) break;
                    memcpy(pipeAddress, s->address, sizeof pipeAddress);
                    memcpy(pipeCount, s->count, sizeof pipeCount);
                    build = false;
                    break;
                }
            }
        }
        if (build) {
            for (pm4::Stream& s : tPipe) {
                if (s.chipId() != stream.chipId()) s = pm4::Stream(stream.chipId());
                s.clear();
            }
        }
        if (tDrawGroup.chipId() != stream.chipId()) tDrawGroup = pm4::Stream(stream.chipId());
        tDrawGroup.clear();
    }
    // where each part's words go: the stream, or with groups the pipeline's group (only while it is made: EMIT_PIPE) and
    // the draw's own group. Without groups every one is the stream, in the order the steps have always had.
    const bool emitPipe = !grouped || build;
    pm4::Stream& sCfg = grouped ? tPipe[kSlotConfig] : stream;
    pm4::Stream& sVs = grouped ? tPipe[kSlotVs] : stream;
    pm4::Stream& sVpc = grouped ? tPipe[kSlotVpc] : stream;
    pm4::Stream& sFs = grouped ? tPipe[kSlotFs] : stream;
    pm4::Stream& sBlend = grouped ? tPipe[kSlotBlend] : stream;
    pm4::Stream& sVin = grouped ? tPipe[kSlotVertexInput] : stream;
    pm4::Stream& sDraw = grouped ? tDrawGroup : stream;

    // --- nothing is refused from here on: the table, then the stream ---
    clock.mark(drawprof::kCheck);
    if (whole) {
        tableStart(tableCpu);
    }
    memset(tableCpu + kTableFbReadFlushAt, 0, 4);   // (the draw's own table: zero before the flush below writes it)
    memcpy(tableCpu + kGfxIboAt, ibos.words, size_t(ibos.count) * 64);
    /*
     * The slots the stages use, and no more: the table is a piece of a slab, zeroed as the slab was taken
     * (CommandQueue::takeBuffer) and written by this draw alone, and a stage reads only as many descriptors as its
     * SP_xS_TEX_COUNT says. All sixteen of both stages, after zeroing the FS's, were some 3.8 KB a draw into
     * write-combined memory -- CoreAnimation's draws bind two to four.
     */
    auto slots = [](const StageTextures& t) { return std::min<uint32_t>(std::max(t.numTex, t.numSamp), kMaxDrawTextureSlots); };
    const uint32_t fsSlots = slots(fsTex), vsSlots = slots(vsTex);
    if (fsSlots != 0) {
        memcpy(tableCpu + kFsTexConstAt, fsTex.texWords, size_t(fsSlots) * sizeof fsTex.texWords[0]);
        memcpy(tableCpu + kFsTexSampAt, fsTex.sampWords, size_t(fsSlots) * sizeof fsTex.sampWords[0]);
    }
    if (vsSlots != 0) {
        memcpy(tableCpu + kVsTexConstAt, vsTex.texWords, size_t(vsSlots) * sizeof vsTex.texWords[0]);
        memcpy(tableCpu + kVsTexSampAt, vsTex.sampWords, size_t(vsSlots) * sizeof vsTex.sampWords[0]);
    }
    MrtWords mrts[kMaxColorOutputs] = {};
    uint32_t srgbMask = 0;
    for (uint32_t i = 0; i < numRt; i++) {
        // (an unwritten slot with no attachment of its own names another attachment's memory: valid, and never written.
        // In a pass of depth alone it names the depth texture's, as RGBA8 -- 4 bytes a pixel as Depth32Float's plane is,
        // so its rows are the depth's rows -- which RB_MRT_CONTROL 0 never lets it write; memory the pass owns rather
        // than address 0, which nothing maps)
        const Attachment a = attachmentOf(pass, i);
        const Texture* named = a.texture != nullptr ? a.texture : firstAttachment(pass) != pass.depth ? firstAttachment(pass) : nullptr;
        if (named == nullptr) {
            const FormatInfo& rgba = *formatInfo(PixelFormat::kRGBA8Unorm);
            const Texture& d = *pass.depth;
            mrts[i] = MrtWords{rbMrtBufInfo(rgba.fmt6, TILE6_LINEAR, rgba.swap), rbMrtPitch(uint32_t(d.bytesPerRow())), rbMrtArrayPitch(uint32_t(d.buffer()->length())),
                               uint32_t(d.gpuAddress()), uint32_t(d.gpuAddress() >> 32), 0, spFsMrtReg(rgba.fmt6, false, false), false};
            continue;
        }
        mrts[i] = a.texture != nullptr ? mrtWords(*named, a.level, a.slice)
                                       : mrtWords(*named, named == attachmentOf(pass, 0).texture ? attachmentOf(pass, 0).level : 0,
                                                  named == attachmentOf(pass, 0).texture ? attachmentOf(pass, 0).slice : 0);
        if (mrts[i].srgb && fs.colorRegid[i] != kRegidNone) srgbMask |= 1u << i;
    }
    // each attachment's bin in a pass drawn in tiles
    for (uint32_t i = 0; gmem != nullptr && i < numRt; i++) {
        if (attachmentOf(pass, i).texture != nullptr) mrts[i].baseGmem = gmem->base[i];
    }
    const a6xx_threadsize fsThreads = fs.k.doubleThreadsize ? THREAD128 : THREAD64;
    const uint32_t* ij = fs.ijRegid;
    clock.mark(drawprof::kTable);

    if (whole) {
        passStart(stream, W, H, table, o, true);
        // a Clear: the 2D engine fills the target before any draw state is written, as turnip's subpass begin does it;
        // the depth attachment's Clear after it (tu_clear_sysmem_attachment, each attachment in turn)
        clearAll(stream, pass, clears, table);
        zsClears(stream, pass, table);
    }
    // A framebuffer fetch reads the target through the texture unit while the RB writes it through the colour CCU: what
    // the draws before this one (or the pass's Clear) wrote is put in memory and the texture caches dropped before it
    // runs -- turnip's barrier for a sysmem feedback loop (FD_CCU_CLEAN_COLOR | FD_CACHE_INVALIDATE), the CCU flush
    // waited for as the tail waits for its own. Within ONE draw nothing orders a pixel's read after an earlier
    // primitive's write of it: Metal's raster order is not kept between overlapping primitives of one draw.
    // In a tile the draws before it wrote GMEM, not memory, so there is nothing to flush; but the texture unit keeps
    // what it read of the bin before (a second fetch in a pass read the tile as it was loaded, probe 9u: 4096 of 4096),
    // so they are waited for and its caches dropped.
    // In raster order the rasterizer orders a fetch after what the fetching draws before it wrote, but knows nothing of
    // the draws before those (fd6_draw.cc: CoreAnimation's label shadow over icons, the first triangle of each quad read
    // another tile): the first fetching draw after one that did not still gets the barrier. SpringBoard with the
    // ordering alone showed a widget's text cut by a band and the App Library's blur in blocks.
    // (in GMEM only: in sysmem the ordering bought nothing measurable over the barrier -- SpringBoard's heaviest passes
    // took some 50 ms either way -- and the barrier is what SpringBoard was looked at with)
    // In sysmem the barrier stays and the rasterizer's ordering comes on top of it, for what the barrier cannot order:
    // one draw's own primitives over each other. RenderBox accumulates a path's coverage by programmable blending --
    // its uber_fragment reads [[color(1)]], a float2, adds its own and writes it back -- with every edge of the path in
    // ONE draw, overlapping; unordered, a fragment read the coverage before the primitive under it had written it, and
    // iconservicesagent's icons came out with rows missing and their right edges cut straight (the contributions of the
    // right-hand edges lost). FLUSH_PER_OVERLAP_AND_OVERWRITE is turnip's mode for a sysmem feedback loop
    // (tu6_emit_prim_mode_sysmem, tu_pipeline.cc:3351-3380): flushed where primitives overlap, nothing where they do not.
    const bool ordered = (fs.fbRead || o.fbReadOrderAll) && o.fbReadOrdered && gmem != nullptr;
    const bool orderedSysmem = fs.fbRead && o.fbReadOrderedSysmem && gmem == nullptr;
    const bool barrier = fs.fbRead && o.fbReadBarrier && (!ordered || !afterFetch);
    // (the CACHE_INVALIDATE event goes down the pipeline behind the draws before it, as turnip's barrier has it -- its
    // events, then the one wait: the home screen's main pass, 117 draws in 56 tiles, 18.19 ms with a wait before it as
    // well, 17.57 without, its paths the same to the pixel, metal_gmem_cycle=0,1024@20, logs/085911-run.log)
    if (barrier && gmem != nullptr) {
        if (!o.fbReadBarrierLight) stream.waitForIdle();
        event(stream, CACHE_INVALIDATE);
        stream.waitForIdle();
    }
    if (barrier && gmem == nullptr) {
        if (o.fbReadSysmemLight && g7) {
            event(stream, PC_CCU_FLUSH_COLOR_TS);
            event(stream, CACHE_INVALIDATE);
            stream.waitForIdle();
        } else {
            stream.waitForIdle();
            eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, table + kTableFbReadFlushAt, kFbReadFlushValue, false);
            waitForWord(stream, table + kTableFbReadFlushAt, kFbReadFlushValue);
            event(stream, CACHE_INVALIDATE);
            stream.waitForIdle();
        }
    }
    // (steps 4-8 as the last pass's memo has them, when everything they read is the same: the step flags, the chip,
    // tiles or not, the depth and stencil attachments -- where they are and how they are laid out -- and each colour
    // target's words, the sRGB mask and the sample count)
    uint32_t passKey[16 + 10 * kMaxColorOutputs];
    uint32_t passKeyCount = 0;
    auto keyAdd = [&](uint64_t v) {
        passKey[passKeyCount++] = uint32_t(v);
        passKey[passKeyCount++] = uint32_t(v >> 32);
    };
    keyAdd(uint64_t(o.zsNone) | uint64_t(o.mrt) << 1 | uint64_t(o.msaaOff) << 2 | uint64_t(o.renderCntl) << 3 | uint64_t(o.renderCntlZero) << 4 |
           uint64_t(o.lrzOff) << 5 | uint64_t(g7) << 6 | uint64_t(gmem != nullptr) << 7 | uint64_t(numRt) << 8 | uint64_t(samples) << 16 |
           uint64_t(srgbMask) << 32);
    keyAdd(uint64_t(uintptr_t(pass.depth)));
    keyAdd(uint64_t(uintptr_t(pass.stencil)));
    if (pass.depth != nullptr) {
        const Texture& d = *pass.depth;
        keyAdd(d.gpuAddress());
        keyAdd(uint64_t(pass.depthLevel) | uint64_t(pass.depthSlice) << 16 | uint64_t(d.format()) << 32);
        keyAdd(d.level(pass.depthLevel).pitch);
        keyAdd(uint64_t(d.depthPlaneBytes()) ^ uint64_t(d.sliceBytes()) << 32);
    }
    for (uint32_t i = 0; i < numRt; i++) {
        const MrtWords& m = mrts[i];
        for (uint32_t w : {m.bufInfo, m.pitch, m.arrayPitch, m.baseLo, m.baseHi, m.baseGmem, m.spFsMrtReg, m.flagLo, m.flagHi, m.flagPitch}) {
            passKey[passKeyCount++] = w;
        }
    }
    const bool passKeyed = gStateMemo;
    const bool passHit = passKeyed && tPass.key.size() == passKeyCount && std::memcmp(tPass.key.data(), passKey, 4ull * passKeyCount) == 0;
    const size_t passFrom = stream.words().size();
    if (passHit) stream.appendWords(tPass.words.data(), tPass.words.size());
    if (!passHit) {
        // 4. no depth attachment (tu6_emit_zs :415-433; fd6 emit_zs(NULL), fd6_gmem.cc:231-247): RB_DEPTH_BUFFER_INFO
        // DEPTH6_NONE with its pitches and bases 0, GRAS_SU_DEPTH_BUFFER_INFO 0, RB_STENCIL_INFO 0
        // With one (tu6_emit_zs :437-475; fd6 emit_zs, fd6_gmem.cc:180-229): DEPTH6_32, the texture's pitch and layer size,
        // its base, BASE_GMEM 0 in sysmem, the same format in GRAS_SU_DEPTH_BUFFER_INFO, the flag buffer 0 (no UBWC), no
        // stencil. A6XX's RB_DEPTH_BUFFER_INFO has no tile field: the RB reads and writes depth TILE6_3, the only layout the
        // hardware has for it (fd6_layout.c:157-164), which is how texture.cpp lays a Depth32Float texture out.
        if (o.zsNone && pass.depth == nullptr) {
            regs(stream, REG_A6XX_RB_DEPTH_BUFFER_INFO, {A6XX_RB_DEPTH_BUFFER_INFO_DEPTH_FORMAT(DEPTH6_NONE), 0, 0, 0, 0, 0});
            reg(stream, REG_A6XX_GRAS_SU_DEPTH_BUFFER_INFO, A6XX_GRAS_SU_DEPTH_BUFFER_INFO_DEPTH_FORMAT(DEPTH6_NONE));
            reg(stream, REG_A6XX_RB_STENCIL_INFO, 0);
        }
        if (pass.depth != nullptr) {
            const Texture& d = *pass.depth;
            // (a depth array's layer: that many tiled planes on, sliceBytes apart)
            const uint64_t depthAt = d.levelAddress(pass.depthLevel) + uint64_t(pass.depthSlice) * d.sliceBytes();
            const a6xx_depth_format depthFormat = d.format() == PixelFormat::kDepth16Unorm ? DEPTH6_16 : DEPTH6_32;
            // (A7XX: RB_DEPTH_BUFFER_INFO names the tile mode itself, TILEMODE bits 5-6, as tu6_emit_zs and fd6 emit_zs write
            // it for their A7XX: TILE6_3, the layout the texture has anyway; LOSSLESSCOMPEN 0, no UBWC depth here)
            regs(stream, REG_A6XX_RB_DEPTH_BUFFER_INFO,
                 {A6XX_RB_DEPTH_BUFFER_INFO_DEPTH_FORMAT(depthFormat) | (g7 ? gen7::A7XX_RB_DEPTH_BUFFER_INFO_TILEMODE(TILE6_3) : 0u), A6XX_RB_DEPTH_BUFFER_PITCH(uint32_t(d.level(pass.depthLevel).pitch)),
                  A6XX_RB_DEPTH_BUFFER_ARRAY_PITCH(uint32_t(d.depthPlaneBytes())), uint32_t(depthAt), uint32_t(depthAt >> 32), gmem != nullptr ? gmem->depthBase : 0u});
            reg(stream, REG_A6XX_GRAS_SU_DEPTH_BUFFER_INFO, A6XX_GRAS_SU_DEPTH_BUFFER_INFO_DEPTH_FORMAT(depthFormat));
            regs(stream, REG_A6XX_RB_DEPTH_FLAG_BUFFER_BASE, {0, 0, 0});
            if (pass.stencil != nullptr) {
                // the S8 plane as a separate stencil buffer (tu6_emit_zs's D32_SFLOAT_S8_UINT branch): SEPARATE_STENCIL, its
                // pitch and layer, its base, BASE_GMEM 0; A6XX's RB_STENCIL_INFO has no tile field -- stencil is TILE6_3, as laid out
                const uint64_t sb = d.gpuAddress() + d.stencilOffset(pass.depthLevel);
                // (A7XX: its TILEMODE, bits 2-3, TILE6_3 as well)
                regs(stream, REG_A6XX_RB_STENCIL_INFO, {A6XX_RB_STENCIL_INFO_SEPARATE_STENCIL | (g7 ? gen7::A7XX_RB_STENCIL_INFO_TILEMODE(TILE6_3) : 0u), uint32_t(d.stencilPitch(pass.depthLevel) >> 6), uint32_t(d.stencilPlaneBytes(pass.depthLevel) >> 6),
                                                        uint32_t(sb), uint32_t(sb >> 32), gmem != nullptr ? gmem->stencilBase : 0u});
            } else {
                reg(stream, REG_A6XX_RB_STENCIL_INFO, 0);
            }
        }
        // 5. the colour target (tu6_emit_mrt, tu_cmd_buffer.cc:482-576; r3d_dst, tu_clear_blit.cc:1380-1408; fd6 emit_mrt,
        // fd6_gmem.cc:60-147): RB_MRT[0]'s six registers as one pkt4 (BUF_INFO, PITCH, ARRAY_PITCH, BASE lo/hi, BASE_GMEM;
        // a seventh would land in RB_MRT_CONTROL[1]), SP_FS_MRT_REG[0], the flag buffer's three words 0 (no UBWC; inert
        // while RB_RENDER_CNTL.FLAG_MRTS is clear), GRAS_LRZ_MRT_BUF_INFO_0 the format, dither off, the sRGB bit in both
        // copies, GRAS_MAX_LAYER_INDEX 0
        // ...and RB_MRT[i] / SP_FS_MRT_REG[i] / the flag buffer for each further target the FS writes, the sRGB bit of each
        // in both copies (SRGB_MRTn is bit n in both registers)
        if (o.mrt) {
            for (uint32_t i = 0; i < numRt; i++) {
                const MrtWords& m = mrts[i];
                // (A7XX: a target with a flag buffer says so in its own BUF_INFO, LOSSLESSCOMPEN, bit 11; RB_RENDER_CNTL has
                // no FLAG_MRTS there -- a6xx.xml's A7XX- variants of both)
                const uint32_t bufInfo = m.bufInfo | (g7 && m.flagPitch != 0 ? 0x800u : 0u);
                regs(stream, regRbMrt(REG_A6XX_RB_MRT_BUF_INFO, i), {bufInfo, m.pitch, m.arrayPitch, m.baseLo, m.baseHi, m.baseGmem});
                reg(stream, regSpFsMrtReg(i), m.spFsMrtReg);
                regs(stream, regRbMrtFlagBuffer(REG_A6XX_RB_MRT_FLAG_BUFFER_ADDR, i), {m.flagLo, m.flagHi, m.flagPitch});
            }
            reg(stream, REG_A6XX_GRAS_LRZ_MRT_BUF_INFO_0, A6XX_GRAS_LRZ_MRT_BUF_INFO_0_COLOR_FORMAT(mrtFormatOf(mrts[0].bufInfo)));
            reg(stream, REG_A6XX_RB_DITHER_CNTL, 0);
            reg(stream, REG_A6XX_RB_SRGB_CNTL, srgbMask);
            reg(stream, REG_A6XX_SP_SRGB_CNTL, srgbMask);
            reg(stream, REG_A6XX_GRAS_MAX_LAYER_INDEX, 0);
        }
        // 6. one sample (tu6_emit_msaa, tu_cmd_buffer.cc:892-910; fd6 emit_msaa, fd6_gmem.cc:1037-1061): RAS_MSAA_CNTL 0 and
        // DEST_MSAA_CNTL MSAA_DISABLE in the three blocks, the sample-location configs 0 (fd6_context.cc:300-306),
        // RB_BLIT_GMEM_MSAA_CNTL 0 (fd6's)
        // ...or a multisample pass's count in all three blocks without MSAA_DISABLE, as tu6_emit_msaa writes it: the GRAS
        // covers samples, the RB writes each covered one, the FS still runs once a pixel (no sample shading). The sample
        // configs stay 0, the standard locations (tu6_emit_sample_locations without custom ones).
        if (o.msaaOff) {
            const a3xx_msaa_samples m = samples == 4 ? MSAA_FOUR : samples == 2 ? MSAA_TWO : MSAA_ONE;
            regs(stream, REG_A6XX_SP_TP_RAS_MSAA_CNTL, {A6XX_SP_TP_RAS_MSAA_CNTL_SAMPLES(m),
                                                        m == MSAA_ONE ? A6XX_SP_TP_DEST_MSAA_CNTL_MSAA_DISABLE : A6XX_SP_TP_DEST_MSAA_CNTL_SAMPLES(m)});
            reg(stream, REG_A6XX_SP_TP_SAMPLE_CONFIG, 0);
            regs(stream, REG_A6XX_GRAS_RAS_MSAA_CNTL, {A6XX_GRAS_RAS_MSAA_CNTL_SAMPLES(m),
                                                       m == MSAA_ONE ? A6XX_GRAS_DEST_MSAA_CNTL_MSAA_DISABLE : A6XX_GRAS_DEST_MSAA_CNTL_SAMPLES(m), 0});   // ..., GRAS_SAMPLE_CONFIG
            regs(stream, REG_A6XX_RB_RAS_MSAA_CNTL, {A6XX_RB_RAS_MSAA_CNTL_SAMPLES(m),
                                                     m == MSAA_ONE ? A6XX_RB_DEST_MSAA_CNTL_MSAA_DISABLE : A6XX_RB_DEST_MSAA_CNTL_SAMPLES(m), 0});       // ..., RB_SAMPLE_CONFIG
            reg(stream, REG_A6XX_RB_BLIT_GMEM_MSAA_CNTL, 0);
        }
        // 7. RB_RENDER_CNTL: CCUSINGLECACHELINESIZE 2 in both pipelines (tu_cmd_buffer.cc:633-693; fd6_gmem.cc:531-552), 0 in
        // r3d_dst (tu_clear_blit.cc:1408) -- renderCntlZero for the bisect. A plain type-4: has_cp_reg_write is false here.
        if (o.renderCntl && g7 && gmem == nullptr) {
            // A7XX: RB_RENDER_CNTL without the CCU line size or the flag mask, and GRAS_SU_RENDER_CNTL beside it, both 0 in a
            // sysmem pass (freedreno's FD730 stream). A draw for tiles leaves them to encodeGmem: replayed in the binning
            // pass it would take BINNING away (freedreno's draws do not write them; update_render_cntl does, per pass)
            reg(stream, REG_A6XX_RB_RENDER_CNTL, 0);
            gen7::raw(stream, 0x8116, 0);   // GRAS_SU_RENDER_CNTL
        }
        if (o.renderCntl && !g7) {
            uint32_t flagMrts = 0;
            for (uint32_t i = 0; i < numRt; i++) flagMrts |= mrts[i].flagPitch != 0 ? 1u << i : 0u;
            reg(stream, REG_A6XX_RB_RENDER_CNTL, o.renderCntlZero ? 0u : rbRenderCntlSysmem() | A6XX_RB_RENDER_CNTL_FLAG_MRTS(flagMrts));
        }
        // 8. LRZ off (tu_lrz.cc:936-944 via a zero state; r3d :1622-1623; fd6 build_lrz with no zsbuf, fd6_emit.cc:262-270)
        // and fd6's zeroed LRZ buffer registers (emit_lrz, fd6_gmem.cc:250-260): BASE (2), PITCH, FAST_CLEAR_BUFFER_BASE (2)
        if (o.lrzOff) {
            reg(stream, REG_A6XX_GRAS_LRZ_CNTL, 0);
            reg(stream, REG_A6XX_RB_LRZ_CNTL, 0);
            regs(stream, REG_A6XX_GRAS_LRZ_BUFFER_BASE, {0, 0, 0, 0, 0});
            if (g7) {
                gen7::raw(stream, 0x810b, 0);   // GRAS_LRZ_CNTL2
                gen7::raw(stream, 0x8113, 0);   // GRAS_LRZ_DEPTH_BUFFER_INFO: DEPTH6_NONE
            }
        }
    }
    if (passKeyed && !passHit) {
        tPass.key.assign(passKey, passKey + passKeyCount);
        tPass.words.assign(stream.words().begin() + ptrdiff_t(passFrom), stream.words().end());
    }
    // 9. program config (tu6_emit_program_config, tu_pipeline.cc:1272-1300; fd6 setup_config_stateobj, fd6_program.cc:
    // 400-458): HLSQ_INVALIDATE_CMD for the five graphics stages and the 3D IBOs, then SP_xS_CONFIG / HLSQ_xS_CNTL per
    // stage with HS, DS and GS off (NTEX = NSAMP = num_samp = 0; CONSTLEN in the field's units of 4 vec4, the FS's 0 is
    // ENABLED alone), SP_IBO_COUNT 0 (fd6's nibo(fs))
    if (o.programConfig && emitPipe) {
        // (A7XX: and the graphics stages' bindless sets, GFX_BINDLESS 0xff, as fd6_build_bindless_state<A7XX> invalidates
        // them before it points SP_BINDLESS_BASE at a table)
        reg(sCfg, REG_A6XX_HLSQ_INVALIDATE_CMD,
            A6XX_HLSQ_INVALIDATE_CMD_VS_STATE | A6XX_HLSQ_INVALIDATE_CMD_HS_STATE | A6XX_HLSQ_INVALIDATE_CMD_DS_STATE |
                A6XX_HLSQ_INVALIDATE_CMD_GS_STATE | A6XX_HLSQ_INVALIDATE_CMD_FS_STATE | A6XX_HLSQ_INVALIDATE_CMD_GFX_IBO |
                (g7 && ibos.count != 0 ? gen7::A7XX_HLSQ_INVALIDATE_CMD_GFX_BINDLESS(0xff) : 0u));
        // (A7XX: a stage with IBOs reads them bindless, BINDLESS_IBO, the compiler having made them set 0's descriptors)
        // NIBO is ir3_shader_nibo, the stage's buffers and images (num_ibos)
        const uint32_t vsBindlessIbo = g7 && gfxIboCount(vs.k) != 0 ? A6XX_SP_VS_CONFIG_BINDLESS_IBO : 0u;
        const uint32_t fsBindlessIbo = g7 && gfxIboCount(fs.k) != 0 ? A6XX_SP_VS_CONFIG_BINDLESS_IBO : 0u;
        reg(sCfg, REG_A6XX_SP_VS_CONFIG, spXsConfig(vs.k.numSamp, vs.k.numSamp, gfxIboCount(vs.k)) | vsBindlessIbo);
        reg(sCfg, REG_A6XX_HLSQ_VS_CNTL, hlsqVsCntl(vs.k.constlen));
        reg(sCfg, REG_A6XX_SP_HS_CONFIG, 0);
        reg(sCfg, REG_A6XX_HLSQ_HS_CNTL, 0);
        reg(sCfg, REG_A6XX_SP_DS_CONFIG, 0);
        reg(sCfg, REG_A6XX_HLSQ_DS_CNTL, 0);
        reg(sCfg, REG_A6XX_SP_GS_CONFIG, 0);
        reg(sCfg, REG_A6XX_HLSQ_GS_CNTL, 0);
        reg(sCfg, REG_A6XX_SP_FS_CONFIG, spXsConfig(fs.k.numSamp, fs.k.numSamp, gfxIboCount(fs.k)) | fsBindlessIbo);
        reg(sCfg, REG_A6XX_HLSQ_FS_CNTL, hlsqFsCntl(fs.k.constlen));
    }
    if (o.programConfig) {
        // the 3D IBO table's count (fd6's nibo(fs); here the larger of the two stages', the table being one), and the table
        // itself: CP_LOAD_STATE6 (the plain opcode) of ST6_SHADER into SB6_IBO, as both witnesses load it (tu_pipeline.cc:
        // 183, fd6_image.cc:308-335 -- bindless there, from the table here, the SP_CS_IBO way), then SP_IBO at it
        // (the draw's: the table is its own, turnip's descriptor sets)
        reg(sDraw, REG_A6XX_SP_IBO_COUNT, ibos.count);
        if (ibos.count != 0 && g7) {
            // the A7XX: the table is bindless set 0 (non-bindless IBOs are unreliable on the A730, GPU-PLAN.md section 7):
            // SP_BINDLESS_BASE[0] at it with 64-byte descriptors, then the IBO block prefetched from set 0's start
            // (fd6_build_bindless_state<A7XX>'s graphics branch: CP_LOAD_STATE6 ST6_SHADER SS6_BINDLESS SB6_IBO, the
            // "address" set << 28 | dword offset)
            const uint64_t base = table + kGfxIboAt;
            gen7::raw(sDraw, gen7::REG_A7XX_SP_BINDLESS_BASE, uint32_t(base) | gen7::BINDLESS_DESCRIPTOR_64B);
            gen7::raw(sDraw, gen7::REG_A7XX_SP_BINDLESS_BASE + 1, uint32_t(base >> 32));
            uint32_t w[3] = {loadState6_0(0, ST6_SHADER, SS6_BINDLESS, SB6_IBO, ibos.count), 0, 0};
            sDraw.packet(CP_LOAD_STATE6, w, 3);
        } else if (ibos.count != 0) {
            uint32_t w[3] = {loadState6_0(0, ST6_SHADER, SS6_INDIRECT, SB6_IBO, ibos.count), CP_LOAD_STATE6_1_EXT_SRC_ADDR(uint32_t(table + kGfxIboAt)),
                             CP_LOAD_STATE6_2_EXT_SRC_ADDR_HI(uint32_t((table + kGfxIboAt) >> 32))};
            sDraw.packet(CP_LOAD_STATE6, w, 3);
            reg64(sDraw, REG_A6XX_SP_IBO, table + kGfxIboAt);
        }
    }
    // 10. the two programs (tu6_emit_xs, tu_shader.cc:1238-1356; fd6_emit_shader, fd6_program.cc:100-245): CTRL_REG0 (the
    // VS's MERGEDREGS is bit 20 and it has no THREADSIZE; the FS's has THREADSIZE, VARYING, UNK24 always, MERGEDREGS bit
    // 31), INSTRLEN, the 7-register OBJ_START block with the private memory's address and layout (zeros for a stage with
    // none), HW_STACK_OFFSET the per-SP size as turnip writes it (tu_shader.cc:1328-1338), the ST6_SHADER
    // preload of min(instrlen, 127) units from the 128-byte aligned program, the immediates as compute uploads them
    // (ST6_CONSTANTS, direct, at immediatesOffsetVec4)
    // ... then the pushed constant ranges, indirect, as compute uploads them (fd6_emit_user_consts / tu6_emit_xs's ranges,
    // tu_shader.cc:1397-1421) into the stage's own block
    // (with groups: the program's own registers and immediates are the stage's group, PIPE, written only while it is
    // made; the constants pushed from the bindings and the UBO descriptors the draw's group; a copy into the table
    // stays in the stream -- a group holds register writes and loads alone -- landed before the group loads from it)
    auto programOf = [&](const Stage& s, const Bindings& b, const std::vector<PushedRange>& ranges, const std::vector<uint32_t>& ubos, uint64_t address,
                         uint32_t ctrlReg0, uint32_t regCtrl0, uint32_t regInstrlen, uint32_t regObjFirstExec, uint32_t regHwStackOffset, pm4::Stream& pipe) {
        if (emitPipe) {
            reg(pipe, regCtrl0, ctrlReg0);
            reg(pipe, regInstrlen, s.k.instrlen);
            // (the CS's field helpers: the VS's and the FS's registers lay their fields out the same, and tu6_emit_xs writes
            // every stage's through the VS's)
            const PrivateMemory pm = s.k.pvtmemSize != 0 ? b.privateMemory : PrivateMemory{};
            regs(pipe, regObjFirstExec,
                 {0, uint32_t(address), uint32_t(address >> 32), A6XX_SP_CS_PVT_MEM_PARAM_MEMSIZEPERITEM(pm.perFiber), uint32_t(pm.address),
                  uint32_t(pm.address >> 32), A6XX_SP_CS_PVT_MEM_SIZE_TOTALPVTMEMSIZE(pm.perSp) | (pm.perWave ? A6XX_SP_CS_PVT_MEM_SIZE_PERWAVEMEMLAYOUT : 0u)});
            reg(pipe, regHwStackOffset, A6XX_SP_CS_PVT_MEM_HW_STACK_OFFSET_OFFSET(pm.perSp));
            if (g7) {
                // A7XX (fd6_emit_shader): SP_xS_VGPR_CONFIG 0 after the stack offset, and no instruction preload -- the SP
                // fetches from OBJ_START, as compute does on this chip (GPU-PLAN.md section 7)
                gen7::raw(pipe, s.kind == kStageVertex ? 0xa82du : 0xaa01u, 0);   // SP_VS_VGPR_CONFIG / SP_FS_VGPR_CONFIG
            } else {
                loadIndirect(pipe, s, ST6_SHADER, 0, std::min(s.k.instrlen, kInstrCacheSize), address);
            }
            if (s.k.numImmediates != 0) {
                std::vector<uint32_t> imm(s.k.immediates, s.k.immediates + s.k.numImmediates);
                imm.resize((imm.size() + 3) & ~size_t(3), 0);
                loadDirect(pipe, s, ST6_CONSTANTS, s.k.immediatesOffsetVec4, uint32_t(imm.size() / 4), imm.data(), uint32_t(imm.size()));
            }
        }
        for (const PushedRange& r : ranges) {
            if (r.copy) {
                // (the copy landed before the load reads it: CP_WAIT_MEM_WRITES, then the micro engine caught up, as
                // turnip waits after its own CP_MEM_TO_MEM)
                stream.memcpy(table + r.copyAt, r.from, r.units * 4);
                stream.packet(pm4::kWaitMemWrites, nullptr, 0);
                stream.waitForMe();
                loadIndirect(sDraw, s, ST6_CONSTANTS, r.offsetVec4, r.units, table + r.copyAt);
            } else if (r.wordsCount != 0) {
                loadDirect(sDraw, s, ST6_CONSTANTS, r.offsetVec4, r.units, rangeWords.data() + r.wordsOff, r.wordsCount);
            } else {
                loadIndirect(sDraw, s, ST6_CONSTANTS, r.offsetVec4, r.units, r.from);
            }
        }
        // the UBO descriptors from the packet, before the constants in Gallium's order (fd6_emit_user_consts :332-337;
        // the two loads do not overlap, so the order is the witness's and nothing more)
        if (!ubos.empty()) {
            loadDirect(sDraw, s, ST6_UBO, 0, uint32_t(ubos.size() / 2), ubos.data(), uint32_t(ubos.size()));
        }
    };
    if (o.programVs) {
        programOf(vs, vsBindings, vsRanges, vsUbos, vsProgram, spVsCtrlReg0(uint32_t(vs.k.maxReg + 1), uint32_t(vs.k.maxHalfReg + 1), vs.k.branchstackHw, vs.k.mergedRegs, vs.k.earlyPreamble),
                  REG_A6XX_SP_VS_CTRL_REG0, REG_A6XX_SP_VS_INSTRLEN, REG_A6XX_SP_VS_OBJ_FIRST_EXEC_OFFSET, REG_A6XX_SP_VS_PVT_MEM_HW_STACK_OFFSET, sVs);
    }
    // 10a. the VS's driver params, every draw since they are the draw's own (tu6_emit_vs_params, tu_cmd_buffer.cc:
    // 6135-6205: one vec4 of draw id, vertex offset, first instance, 0). The AIR front end reads Metal's [[base_vertex]]
    // as first_vertex and makes [[instance_id]] the hardware's zero-based id plus base_instance, so a VS with either
    // reads these; the vertex offset is the one VFD_INDEX_OFFSET adds, the base vertex of an indexed draw or the
    // vertex start of the other kind, as Vulkan's firstVertex is.
    if (vs.k.driverParamsOffsetVec4 >= 0) {
        const uint32_t params[4] = {0, draw.indexBuffer != nullptr ? uint32_t(draw.baseVertex) : draw.vertexStart, draw.baseInstance, 0};
        loadDirect(sDraw, vs, ST6_CONSTANTS, uint32_t(vs.k.driverParamsOffsetVec4), 1, params, 4);
    }
    if (o.programFs) {
        programOf(fs, fsBindings, fsRanges, fsUbos, fsProgram,
                  spFsCtrlReg0(uint32_t(fs.k.maxReg + 1), uint32_t(fs.k.maxHalfReg + 1), fs.k.branchstackHw, fsThreads, fs.totalIn != 0, fs.needFullQuad != 0,
                               fs.needPixlod != 0, fs.k.earlyPreamble, fs.k.mergedRegs),
                  REG_A6XX_SP_FS_CTRL_REG0, REG_A6XX_SP_FS_INSTRLEN, REG_A6XX_SP_FS_OBJ_FIRST_EXEC_OFFSET, REG_A6XX_SP_FS_PVT_MEM_HW_STACK_OFFSET, sFs);
    }
    // 10b. the FS's textures and samplers, Gallium's FS_TEX group in its order (fd6_texture.cc:593-687): the samplers into
    // SB6_FS_TEX as ST6_SHADER (16 bytes a unit), their pointer, the textures as ST6_CONSTANTS (64), their pointer, the
    // count; SP_FS_TEX_COUNT 0 without textures, so that no earlier owner's count is left (the register is context state).
    // SP_FS_CONFIG's NTEX and NSAMP (step 9) stay ir3's num_samp, as compute leaves SP_CS_CONFIG's.
    if (o.fsTextures) {
        if (fsTex.numTex != 0) {
            uint32_t w[3] = {loadState6_0(0, ST6_SHADER, SS6_INDIRECT, SB6_FS_TEX, fsTex.numSamp), CP_LOAD_STATE6_1_EXT_SRC_ADDR(uint32_t(table + kFsTexSampAt)),
                             CP_LOAD_STATE6_2_EXT_SRC_ADDR_HI(uint32_t((table + kFsTexSampAt) >> 32))};
            sDraw.packet(CP_LOAD_STATE6_FRAG, w, 3);
            reg64(sDraw, REG_A6XX_SP_FS_TEX_SAMP, table + kFsTexSampAt);
            uint32_t t[3] = {loadState6_0(0, ST6_CONSTANTS, SS6_INDIRECT, SB6_FS_TEX, fsTex.numTex), CP_LOAD_STATE6_1_EXT_SRC_ADDR(uint32_t(table + kFsTexConstAt)),
                             CP_LOAD_STATE6_2_EXT_SRC_ADDR_HI(uint32_t((table + kFsTexConstAt) >> 32))};
            sDraw.packet(CP_LOAD_STATE6_FRAG, t, 3);
            reg64(sDraw, REG_A6XX_SP_FS_TEX_CONST, table + kFsTexConstAt);
        }
        reg(sDraw, REG_A6XX_SP_FS_TEX_COUNT, fsTex.numTex);
    }
    // 10c. the VS's, the same group by CP_LOAD_STATE6_GEOM into SB6_VS_TEX (fd6_texture.cc's VS_TEX); its count as well
    // written 0 without textures, so that no earlier owner's stays
    if (o.vsTextures) {
        if (vsTex.numTex != 0) {
            uint32_t w[3] = {loadState6_0(0, ST6_SHADER, SS6_INDIRECT, SB6_VS_TEX, vsTex.numSamp), CP_LOAD_STATE6_1_EXT_SRC_ADDR(uint32_t(table + kVsTexSampAt)),
                             CP_LOAD_STATE6_2_EXT_SRC_ADDR_HI(uint32_t((table + kVsTexSampAt) >> 32))};
            sDraw.packet(CP_LOAD_STATE6_GEOM, w, 3);
            reg64(sDraw, REG_A6XX_SP_VS_TEX_SAMP, table + kVsTexSampAt);
            uint32_t t[3] = {loadState6_0(0, ST6_CONSTANTS, SS6_INDIRECT, SB6_VS_TEX, vsTex.numTex), CP_LOAD_STATE6_1_EXT_SRC_ADDR(uint32_t(table + kVsTexConstAt)),
                             CP_LOAD_STATE6_2_EXT_SRC_ADDR_HI(uint32_t((table + kVsTexConstAt) >> 32))};
            sDraw.packet(CP_LOAD_STATE6_GEOM, t, 3);
            reg64(sDraw, REG_A6XX_SP_VS_TEX_CONST, table + kVsTexConstAt);
        }
        reg(sDraw, REG_A6XX_SP_VS_TEX_COUNT, vsTex.numTex);
    }
    // 11. the vertex fetch with no attributes (tu6_emit_vs, tu_shader.cc:1902-1967; fd6 emit_vs_system_values,
    // fd6_program.cc:510-556): PC/VFD_MULTIVIEW_CNTL 0, VFD_CONTROL_0 0 (no fetches, no decodes), VFD_CONTROL_1 with the
    // VS's vertex and instance id registers (kRegidNone for the rest), the HS/DS/GS id registers all kRegidNone
    // (VFD_CONTROL_2..5 for NULL stages, :1972-2036), VFD_CONTROL_6 0 (no primitive id), VFD_INDEX_OFFSET = vertexStart
    // (added to the vertex id through the static VFD_ADD_OFFSET.VERTEX: Metal's [[vertex_id]] includes it), the instance
    // start 0, PC_RESTART_INDEX all ones (fd6_draw.cc:416-422)
    // With [[stage_in]] attributes: VFD_CONTROL_0 counts them, the decode and destination tables follow by attribute,
    // each used fetch by Metal buffer index (BASE, SIZE to the bound end, STRIDE); the 32 fetch sizes were zeroed at the
    // batch start, so an unused fetch reads nothing (fd6_emit.cc:1056-1059).
    // (with groups: the counts and system values the VS group's, as tu6_emit_vs has them; the decode and destination
    // tables the vertex input group, turnip's TU_DYNAMIC_STATE_VERTEX_INPUT; the buffers, offsets and first instance the
    // draw's; the restart index in the stream, as tu_CmdBindIndexBuffer writes it outside any group)
    if (o.vfd) {
        if (emitPipe) {
            reg(sVs, REG_A6XX_PC_MULTIVIEW_CNTL, 0);
            reg(sVs, REG_A6XX_VFD_MULTIVIEW_CNTL, 0);
            regs(sVs, REG_A6XX_VFD_CONTROL_0,
                 {A6XX_VFD_CONTROL_0_FETCH_CNT(fetch.count) | A6XX_VFD_CONTROL_0_DECODE_CNT(fetch.count),
                  vfdControl1(vs.vertexIdRegid, vs.instanceIdRegid, kRegidNone, kRegidNone), vfdControl2None(), vfdControl3None(), vfdControl4None(),
                  vfdControl5None(), 0});
        }
        if (fetch.count != 0) {
            if (emitPipe) {
                std::vector<uint32_t> dec, dst;
                for (uint32_t loc = 0; loc < fetch.count; loc++) {
                    dec.push_back(fetch.decode[loc]);
                    dec.push_back(fetch.stepRate[loc]);
                    dst.push_back(fetch.dest[loc]);
                }
                sVin.registers(REG_A6XX_VFD_DECODE_INSTR, dec.data(), uint32_t(dec.size()));
                sVin.registers(REG_A6XX_VFD_DEST_CNTL_INSTR, dst.data(), uint32_t(dst.size()));
            }
            for (uint32_t bi = 0; bi < kMaxVertexBuffers; bi++) {
                if (!fetch.used[bi]) continue;
                regs(sDraw, regVfdFetchBase(bi), {uint32_t(fetch.base[bi]), uint32_t(fetch.base[bi] >> 32), fetch.size[bi], fetch.stride[bi]});
            }
        }
        // the vertex id's offset (an indexed draw's base vertex) and the first instance, as tu6_emit_vs_params writes
        // them (tu_cmd_buffer.cc:6178-6180): the fetch of per-instance attributes starts there, while the instance id
        // the VS reads stays zero based and Metal's base is added from the driver params below; the restart index the
        // index type's all-ones (vk_index_to_restart: 0xffff for 16-bit indices, tu_cmd_buffer.cc:2840-2862)
        regs(sDraw, REG_A6XX_VFD_INDEX_OFFSET, {draw.indexBuffer != nullptr ? uint32_t(draw.baseVertex) : draw.vertexStart, draw.baseInstance});
        reg(stream, REG_A6XX_PC_RESTART_INDEX, draw.indexBuffer != nullptr && draw.indexType == 0 ? 0xffffu : 0xffffffffu);
    }
    // (steps 12-14 as the pipeline's memo has them, once a draw of it has written them)
    const size_t memoFrom = stream.words().size();

    if (memoHit) stream.appendWords(memo->words.data(), memo->words.size());
    // 12. the VPC link (tu6_emit_vpc, tu_pipeline.cc:890-1070; fd6 emit_vpc, fd6_program.cc:558-908) from render::link's
    // result: SP_VS_OUT_REG two entries a register, SP_VS_VPC_DST_REG four locations a register, VPC_VS_PACK (stride,
    // position location, no point size), the clip and layer registers with every location 0xff and both _V2 copies,
    // GRAS_VS_CL_CNTL and GRAS_VS_LAYER_CNTL 0, PC_VS_OUT_CNTL's stride, SP_VS_PRIMITIVE_CNTL.OUT, the eight interp and
    // eight replace-mode registers all written (fd6's form, emit_interp_state :1365-1370; turnip writes none without
    // varyings and a stale PS_REPL from the window server's RECTLIST blit would corrupt the first varying draw),
    // PC_PS_CNTL 0, and stream-out off as tu6_setup_streamout writes it (tu_pipeline.cc:496-512; type-4 here, not
    // CP_CONTEXT_REG_BUNCH)
    if (!memoHit && emitPipe && o.vpc) {
        for (uint32_t i = 0; i < (link.cnt + 1) / 2; i++) {
            const Linkage::Var& a = link.var[2 * i];
            const bool hasB = 2 * i + 1 < link.cnt;
            const Linkage::Var& b = link.var[hasB ? 2 * i + 1 : 2 * i];
            reg(sVpc, regSpVsOutReg(i), spVsOutReg(a.regid, a.compmask, hasB ? b.regid : 0u, hasB ? b.compmask : 0u));
        }
        for (uint32_t i = 0; i < (link.cnt + 3) / 4; i++) {
            uint32_t loc[4] = {0, 0, 0, 0};
            for (uint32_t j = 0; j < 4 && 4 * i + j < link.cnt; j++) loc[j] = link.var[4 * i + j].loc;
            reg(sVpc, regSpVsVpcDstReg(i), spVsVpcDstReg(loc[0], loc[1], loc[2], loc[3]));
        }
        reg(sVpc, REG_A6XX_VPC_VS_PACK, vpcVsPack(link.maxLoc, link.positionLoc, link.psizeLoc));
        reg(sVpc, REG_A6XX_VPC_VS_CLIP_CNTL, vpcVsClipCntl(0));
        reg(sVpc, REG_A6XX_VPC_VS_CLIP_CNTL_V2, vpcVsClipCntl(0));
        reg(sVpc, REG_A6XX_GRAS_VS_CL_CNTL, grasVsClCntl(0, 0));
        reg(sVpc, REG_A6XX_PC_VS_OUT_CNTL, pcVsOutCntl(link.maxLoc, link.psizeLoc != kLocNone));
        reg(sVpc, REG_A6XX_SP_VS_PRIMITIVE_CNTL, spVsPrimitiveCntl(link.cnt));
        reg(sVpc, REG_A6XX_VPC_VS_LAYER_CNTL, vpcVsLayerCntl());
        reg(sVpc, REG_A6XX_VPC_VS_LAYER_CNTL_V2, vpcVsLayerCntl());
        reg(sVpc, REG_A6XX_GRAS_VS_LAYER_CNTL, 0);
        sVpc.registers(regVpcVaryingInterpMode(0), link.interpMode, kVpcVaryingRegs);
        sVpc.registers(regVpcVaryingPsReplMode(0), link.psReplMode, kVpcVaryingRegs);
        reg(sVpc, REG_A6XX_PC_PS_CNTL, 0);
        if (g7) {
            gen7::raw(sVpc, 0x8110, 0x2);   // GRAS_UNKNOWN_8110, as fd6_program.cc writes it for A7XX beside PC_PS_CNTL
            gen7::raw(sVpc, 0xa9aa, 0);     // HLSQ_FS_UNKNOWN_A9AA: CONSTS_LOAD_DISABLE clear
        }
        reg(sVpc, REG_A6XX_VPC_SO_CNTL, 0);
        reg(sVpc, REG_A6XX_VPC_SO_STREAM_CNTL, 0);
        reg(sVpc, REG_A6XX_PC_SO_STREAM_CNTL, 0);
    }
    // 13. the FS's inputs (tu6_emit_fs_inputs, tu_shader.cc:1627-1812; fd6 emit_fs_inputs, fd6_program.cc:921-1112):
    // SP_FS_PREFETCH_CNTL with no prefetch commands and IJ_WRITE_DISABLE when no perspective pixel barycentric is read;
    // the five HLSQ_CONTROL registers (PRIMALLOCTHRESHOLD 7 for this chip; the regids, kRegidNone where unread; the ij
    // registers in ir3_bary order into the register fields' order); HLSQ_FS_CNTL_0; GRAS_CNTL and RB_RENDER_CONTROL0
    // with the same IJ bits and COORD_MASK (IJ_LINEAR_PIXEL also when the FS reads its face or its coordinate: need_size,
    // :1747-1756), RB_RENDER_CONTROL0's UNK10 with varyings, RB_RENDER_CONTROL1 from the face/sample regids; the
    // sample registers (:1773-1782): PER_SAMP_MODE in RB_ and GRAS_SAMPLE_CNTL for a stage that runs once a sample, the
    // sample id's flag where it is read, the fragment coordinate at the sample then (FRAGCOORD_SAMPLE), 0 otherwise;
    // VPC_VAR_DISABLE[0..3] = ~varmask; VPC_CNTL_0 with NUMNONPOSVAR = total_in
    const bool perSamp = fs.perSamp != 0;
    const a6xx_fragcoord_sample_mode fragcoordMode = perSamp ? FRAGCOORD_SAMPLE : FRAGCOORD_CENTER;
    const bool needSize = validReg(fs.faceRegid) || fs.fragcoordCompmask != 0;
    const uint32_t ijbits = ijBits(ij, needSize, perSamp && validReg(ij[IJ_PERSP_CENTER_RHW]));
    if (!memoHit && emitPipe && o.fsInputs) {
        {
            // with the prefetch commands after it in the same pkt4 (fd6 emit_fs_inputs, fd6_program.cc:947-971; A6XX keeps the
            // slots in the command, no SP_FS_BINDLESS_PREFETCH_CMD)
            uint32_t w[1 + kMaxSamplerPrefetch];
            w[0] = spFsPrefetchCntl(fs.numSamplerPrefetch, !validReg(ij[IJ_PERSP_PIXEL]), fs.prefetchEndOfQuad != 0);
            // (A7XX: CONSTSLOTID and CONSTSLOTID4COORD 0x1ff, none, as fd6_program.cc writes them; its commands have their
            // own field positions with the slots 0, and the slots go into SP_FS_BINDLESS_PREFETCH_CMD[i], bindless or not)
            if (g7) w[0] |= 0x1ffu << 6 | 0x1ffu << 16;
            for (uint32_t i = 0; i < fs.numSamplerPrefetch; i++) {
                const SamplerPrefetch& pf = fs.prefetch[i];
                w[1 + i] = g7 ? gen7::spFsPrefetchCmd(pf.src, pf.dst, pf.wrmask, pf.half != 0, pf.cmd)
                              : spFsPrefetchCmd(pf.src, pf.sampId, pf.texId, pf.dst, pf.wrmask, pf.half != 0, pf.cmd);
            }
            sFs.registers(REG_A6XX_SP_FS_PREFETCH_CNTL, w, 1 + fs.numSamplerPrefetch);
            for (uint32_t i = 0; g7 && i < fs.numSamplerPrefetch; i++) {
                gen7::raw(sFs, gen7::REG_A6XX_SP_FS_BINDLESS_PREFETCH_CMD + i, gen7::spFsBindlessPrefetchCmd(fs.prefetch[i].sampId, fs.prefetch[i].texId));
            }
        }
        regs(sFs, REG_A6XX_HLSQ_CONTROL_1_REG,
             {hlsqControl1Reg(), hlsqControl2Reg(fs.faceRegid, fs.sampleIdRegid, fs.sampleMaskInRegid, ij[IJ_PERSP_CENTER_RHW]),
              hlsqControl3Reg(ij[IJ_PERSP_PIXEL], ij[IJ_LINEAR_PIXEL], ij[IJ_PERSP_CENTROID], ij[IJ_LINEAR_CENTROID]),
              hlsqControl4Reg(ij[IJ_PERSP_SAMPLE], ij[IJ_LINEAR_SAMPLE], fs.fragCoordRegid, validReg(fs.fragCoordRegid) ? fs.fragCoordRegid + 2 : kRegidNone),
              hlsqControl5Reg()});
        if (g7) {
            // HLSQ_UNKNOWN_A9AE (fd6_program.cc, A7XX): how many registers the system values above fill -- two per ij
            // pair, one for CENTER_RHW, the face, the sample id and mask, two each for the xy and zw coordinates --
            // with UNK8 and UNK9 set
            uint32_t sysvalRegs = 0;
            for (uint32_t i = 0; i < kIjCount; i++) {
                if (validReg(ij[i])) sysvalRegs += i == IJ_PERSP_CENTER_RHW ? 1 : 2;
            }
            for (uint32_t r : {fs.faceRegid, fs.sampleIdRegid, fs.sampleMaskInRegid}) sysvalRegs += validReg(r) ? 1 : 0;
            sysvalRegs += validReg(fs.fragCoordRegid) ? 4 : 0;   // (xy and zw: the coordinate's two pairs)
            gen7::raw(sFs, 0xa9ae, sysvalRegs | 0x300u);
        }
        reg(sFs, REG_A6XX_HLSQ_FS_CNTL_0, hlsqFsCntl0(fsThreads, fs.totalIn != 0));
        reg(sFs, REG_A6XX_GRAS_CNTL, grasCntl(ijbits, fs.fragcoordCompmask));
        regs(sFs, REG_A6XX_RB_RENDER_CONTROL0,
             {rbRenderControl0(ijbits, fs.fragcoordCompmask, fs.totalIn != 0),
              rbRenderControl1(validReg(fs.faceRegid), validReg(fs.sampleIdRegid), validReg(fs.sampleMaskInRegid), validReg(ij[IJ_PERSP_CENTER_RHW]),
                               fragcoordMode)});
        reg(sFs, REG_A6XX_RB_SAMPLE_CNTL, perSamp ? A6XX_RB_SAMPLE_CNTL_PER_SAMP_MODE : 0u);
        reg(sFs, REG_A6XX_GRAS_LRZ_PS_INPUT_CNTL,
            (validReg(fs.sampleIdRegid) ? A6XX_GRAS_LRZ_PS_INPUT_CNTL_SAMPLEID : 0u) | A6XX_GRAS_LRZ_PS_INPUT_CNTL_FRAGCOORDSAMPLEMODE(fragcoordMode));
        reg(sFs, REG_A6XX_GRAS_SAMPLE_CNTL, perSamp ? A6XX_GRAS_SAMPLE_CNTL_PER_SAMP_MODE : 0u);
        uint32_t disable[kVpcVarDisableRegs];
        for (uint32_t i = 0; i < kVpcVarDisableRegs; i++) disable[i] = vpcVarDisable(link.varmask[i]);
        sFs.registers(regVpcVarDisable(0), disable, kVpcVarDisableRegs);
        reg(sFs, REG_A6XX_VPC_CNTL_0, vpcCntl0(fs.totalIn, kLocNone, fs.totalIn != 0, kLocNone));
    }
    // 14. the FS's outputs (tu6_emit_fs_outputs, tu_shader.cc:1816-1898; fd6 emit_fs_outputs :1114-1184 and
    // build_prog_fb_rast, fd6_emit.cc:302-350): SP_FS_OUTPUT_CNTL0 with no depth/sample-mask/stencil register, MRT 1 in
    // both CNTL1 copies, SP_FS_OUTPUT_REG[0] the colour register, RENDER_COMPONENTS 0xf for the one target in both
    // copies, RB_FS_OUTPUT_CNTL0 0 (nothing but colour is written)
    // (with MRT n and SP_FS_OUTPUT_REG[0 .. n-1] for an FS that writes n targets: the registers run on from CNTL1)
    if (!memoHit && emitPipe && o.fsOutputs) {
        // (the components of a slot drawn as unwritten -- no attachment for it in this pass -- taken out of the link's)
        uint32_t components = link.mrtComponents;
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            if (fs.colorRegid[i] == kRegidNone) components &= ~(0xfu << (4 * i));
        }
        // (a depth written by the stage, into a pass with a depth attachment: its register, and FRAG_WRITES_Z, as
        // tu6_emit_fs_outputs sets them for a stage writing FRAG_RESULT_DEPTH)
        const bool fragDepth = fs.depthRegid != kRegidNone && pass.depth != nullptr;
        std::vector<uint32_t> out = {components, spFsOutputCntl0(fragDepth ? fs.depthRegid : kRegidNone, kRegidNone, kRegidNone, dual),
                                     A6XX_SP_FS_OUTPUT_CNTL1_MRT(numRt)};
        for (uint32_t i = 0; i < numOut; i++) out.push_back(spFsOutputReg(fs.colorRegid[i], fs.colorHalf[i] != 0));
        sFs.registers(REG_A6XX_SP_FS_RENDER_COMPONENTS, out.data(), uint32_t(out.size()));
        regs(sFs, REG_A6XX_RB_FS_OUTPUT_CNTL0, {(fragDepth ? A6XX_RB_FS_OUTPUT_CNTL0_FRAG_WRITES_Z : 0u) | (dual ? A6XX_RB_FS_OUTPUT_CNTL0_DUAL_COLOR_IN_ENABLE : 0u),
                                                   A6XX_RB_FS_OUTPUT_CNTL1_MRT(numRt), components});
        if (g7) {
            // SP_PS_ALIASED_COMPONENTS_CONTROL and SP_PS_ALIASED_COMPONENTS (fd6_program.cc, A7XX): no output aliased
            const uint32_t none[2] = {0, 0};
            sFs.registers(0xaa02, none, 2);
        }
    }
    if (memo != nullptr && !memoHit && !grouped) {
        std::lock_guard<std::mutex> g(program.memo->lock);
        if (!memo->hasWords) {
            memo->words.assign(stream.words().begin() + ptrdiff_t(memoFrom), stream.words().end());
            memo->hasWords = true;
        }
    }
    // 15. the rasterizer (tu6_emit_rast, tu_pipeline.cc:3120-3218; fd6_rasterizer.cc:22-140): GRAS_CL_CNTL with Metal's
    // [0, 1] depth (ZERO_GB_SCALE_Z) and VP_CLIP_CODE_IGNORE (0xc0, turnip's for Vulkan); GRAS_SU_CNTL the draw's cull
    // (MTLCullMode Front/Back as CULL_FRONT/CULL_BACK) and its front face: FRONT_CW for Metal's Clockwise. Measured, not
    // reasoned: the negative y scale did suggest the opposite, and probe 9cu found every case inverted that way -- T1,
    // counter-clockwise in Metal's NDC, is removed by a back cull only with FRONT_CW set. The facing is judged before the
    // y flip; half-pixel rectangular lines (0x2010); filled polygons in VPC and PC;
    // PC_RASTER_CNTL and VPC_UNKNOWN_9107 0; point size 1 with turnip's limits; polygon offsets 0; the four shading-rate
    // registers 0 (has_legacy_pipeline_shading_rate); GRAS_SC_CNTL for sysmem (:3351-3380); PC_PRIMITIVE_CNTL_0 0 (the
    // first vertex provokes, no restart)
    if (o.rast) {
        // (A7XX: Z_CLAMP_ENABLE always, fd6_rasterizer.cc's ".z_clamp_enable = cso->depth_clamp || CHIP >= A7XX", with
        // the depth clamp registers below holding the viewport's range; VPC_POLYGON_MODE2 and VPC_PRIMITIVE_CNTL_0 as
        // the VPC's own copies; no VPC_UNKNOWN_9107, whose offset is PC_RASTER_CNTL there, and no legacy shading-rate
        // registers, an A6XX feature)
        reg(sDraw, REG_A6XX_GRAS_CL_CNTL, grasClCntl(true, true, false, false, g7));
        reg(sDraw, REG_A6XX_GRAS_SU_CNTL, grasSuCntl(draw.cullMode == 1, draw.cullMode == 2, draw.winding == 0));
        reg(sDraw, REG_A6XX_VPC_POLYGON_MODE, A6XX_VPC_POLYGON_MODE_MODE(POLYMODE6_TRIANGLES));
        reg(sDraw, REG_A6XX_PC_POLYGON_MODE, A6XX_PC_POLYGON_MODE_MODE(POLYMODE6_TRIANGLES));
        if (g7) gen7::raw(sDraw, 0x9307, A6XX_VPC_POLYGON_MODE_MODE(POLYMODE6_TRIANGLES));   // VPC_POLYGON_MODE2
        reg(sDraw, REG_A6XX_PC_RASTER_CNTL, 0);
        if (!g7) reg(sDraw, REG_A6XX_VPC_UNKNOWN_9107, 0);
        regs(sDraw, REG_A6XX_GRAS_SU_POINT_MINMAX, {grasSuPointMinmax(1, 0xffc0), grasSuPointSize(16)});
        regs(sDraw, REG_A6XX_GRAS_SU_POLY_OFFSET_SCALE, {0, 0, 0});
        if (!g7) {
            reg(sDraw, REG_A6XX_RB_UNKNOWN_8A00, 0);
            reg(sDraw, REG_A6XX_RB_UNKNOWN_8A10, 0);
            reg(sDraw, REG_A6XX_RB_UNKNOWN_8A20, 0);
            reg(sDraw, REG_A6XX_RB_UNKNOWN_8A30, 0);
        }
        // a framebuffer fetch in raster order, as Metal's programmable blending reads: the rasterizer holds back a
        // fragment over one not yet written and flushes between them (turnip's rasterization_order_attachment_access,
        // tu_pipeline.cc:3351-3380 and 3955-3983: FLUSH_PER_OVERLAP_AND_OVERWRITE in sysmem, FLUSH_PER_OVERLAP in GMEM)
        reg(sDraw, REG_A6XX_GRAS_SC_CNTL,
            ordered         ? A6XX_GRAS_SC_CNTL_CCUSINGLECACHELINESIZE(2) | A6XX_GRAS_SC_CNTL_SINGLE_PRIM_MODE(FLUSH_PER_OVERLAP)
            : orderedSysmem ? A6XX_GRAS_SC_CNTL_CCUSINGLECACHELINESIZE(2) | A6XX_GRAS_SC_CNTL_SINGLE_PRIM_MODE(FLUSH_PER_OVERLAP_AND_OVERWRITE)
                            : grasScCntlSysmem());
        // primitive restart on for an indexed draw (Metal restarts at the all-ones index; tu6_draw_common's primitive_restart,
        // :5851-5862, which is off for a draw without indices, where the index register would be stale)
        reg(stream, REG_A6XX_PC_PRIMITIVE_CNTL_0, draw.indexBuffer != nullptr ? A6XX_PC_PRIMITIVE_CNTL_0_PRIMITIVE_RESTART : 0u);
        // VPC_PRIMITIVE_CNTL_0, the A7XX VPC's copy (fd6_rasterizer.cc writes the same restart and provoking bits there)
        if (g7) gen7::raw(stream, 0x9109, draw.indexBuffer != nullptr ? A6XX_PC_PRIMITIVE_CNTL_0_PRIMITIVE_RESTART : 0u);
    }
    // 16. the viewport and the scissors (tu6_emit_viewport, tu_pipeline.cc:2432-2540; tu6_emit_scissor :2657-2688):
    // GRAS_CL_VPORT[0]'s six floats with Metal's NEGATIVE y scale (viewportWords: NDC y up, row 0 at the top -- reasoning
    // from the convention, which the probe's orientation line measures), the viewport scissor as the viewport's integer
    // rectangle with BR inclusive, the Z clamps znear..zfar in both GRAS and RB, the guardband from the offsets and scales
    // (fd_calc_guardband; MAX_GB for a 64x64 viewport), the screen scissor as Metal's scissor rectangle (the whole target
    // when none), BR inclusive (both witnesses: the fd6 'off by one' in a6xx-draw.md was spurious)
    if (o.viewportScissor) {
        const ViewportWords v = viewportWords(vp.x, vp.y, vp.width, vp.height, vp.znear, vp.zfar);
        regs(sDraw, regGrasClVport(REG_A6XX_GRAS_CL_VPORT_XOFFSET, 0), {v.xoffset, v.xscale, v.yoffset, v.yscale, v.zoffset, v.zscale});
        const uint32_t vx0 = uint32_t(std::max(0.0, std::floor(vp.x))), vy0 = uint32_t(std::max(0.0, std::floor(vp.y)));   // (clamped to the window)
        const uint32_t vx1 = std::min(W, uint32_t(std::ceil(vp.x + vp.width))) - 1, vy1 = std::min(H, uint32_t(std::ceil(vp.y + vp.height))) - 1;
        regs(sDraw, regGrasScViewportScissor(REG_A6XX_GRAS_SC_VIEWPORT_SCISSOR_TL, 0), {scissorXY(vx0, vy0), scissorXY(vx1, vy1)});
        const float zmin = float(std::min(vp.znear, vp.zfar)), zmax = float(std::max(vp.znear, vp.zfar));
        regs(sDraw, regGrasClZClamp(REG_A6XX_GRAS_CL_Z_CLAMP_MIN, 0), {fui(zmin), fui(zmax)});
        reg(sDraw, REG_A6XX_GRAS_CL_GUARDBAND_CLIP_ADJ, guardbandClipAdj(vp.x + vp.width / 2, vp.width / 2, vp.y + vp.height / 2, -vp.height / 2));
        regs(sDraw, REG_A6XX_RB_Z_CLAMP_MIN, {fui(zmin), fui(zmax)});
        regs(sDraw, regGrasScScreenScissor(REG_A6XX_GRAS_SC_SCREEN_SCISSOR_TL, 0), {scissorXY(sc.x, sc.y), scissorXY(sc.x + sc.width - 1, sc.y + sc.height - 1)});
    }
    // 17. blending off, depth and stencil off (tu_pipeline.cc:2980-3062, 3240-3331; fd6_blend.cc:45-150; fd6_zsa.cc):
    // SP_BLEND_CNTL UNK8 (both pipelines; r3d 0), RB_BLEND_CNTL with every sample and turnip's INDEPENDENT_BLEND,
    // RB_MRT_CONTROL[0] the four-component write mask alone (0x780: turnip's ROP_CLEAR in the inert ROP_CODE field, not
    // fd6's ROP_COPY), RB_MRT_BLEND_CONTROL[0] 0, the blend constant 0, the alpha test off, the depth and stencil
    // registers 0 (EARLY_Z depth plane as r3d; pipelines with depth off write LATE_Z), Z bounds 0..1
    if (o.blendZsa) {
        // (ENABLE_BLEND is a mask of the targets that blend, one bit each; RB_MRT_CONTROL / BLEND_CONTROL per target)
        // (with groups the pipeline's blend group, turnip's TU_DYNAMIC_STATE_BLEND; the constants and the depth and
        // stencil state the draw's)
        if (emitPipe) {
            reg(sBlend, REG_A6XX_SP_BLEND_CNTL,
                A6XX_SP_BLEND_CNTL_ENABLE_BLEND(blendMask) | A6XX_SP_BLEND_CNTL_UNK8 | (dual ? A6XX_SP_BLEND_CNTL_DUAL_COLOR_IN_ENABLE : 0u));
            reg(sBlend, REG_A6XX_RB_BLEND_CNTL,
                rbBlendCntl(true) | A6XX_RB_BLEND_CNTL_ENABLE_BLEND(blendMask) | (dual ? A6XX_RB_BLEND_CNTL_DUAL_COLOR_IN_ENABLE : 0u));
            for (uint32_t i = 0; i < numRt; i++) {
                regs(sBlend, regRbMrt(REG_A6XX_RB_MRT_CONTROL, i), {blends[i].mrtControl, blends[i].mrtBlendControl});
            }
        }
        // the blend constants as floats (tu6_emit_blend_constants), RB_ALPHA_CONTROL 0 after them
        regs(sDraw, REG_A6XX_RB_BLEND_RED_F32, {fui(draw.blendColor[0]), fui(draw.blendColor[1]), fui(draw.blendColor[2]), fui(draw.blendColor[3]), 0});
        // the depth test (tu6_emit_depth_stencil, tu_pipeline.cc:3300-3332: Z_READ with the test, Z_WRITE only with it)
        // and the Z mode (tu6_build_depth_plane_z_mode, tu_cmd_buffer.cc:5538-5583: LATE_Z with the test off or a kill
        // that writes depth, EARLY_Z otherwise); with no depth attachment r3d's zeros and EARLY_Z, as measured
        const bool stencilWrites = st.enabled && (st.front.writeMask != 0 || st.back.writeMask != 0);
        // (the A730 with no depth attachment: LATE_Z, as freedreno and turnip write it whenever the test is off. EARLY_Z
        // there hung the first A730 draw: the HLSQ held the fragment waves for a depth answer that never came --
        // RBBM_STATUS 0xe20095, HLSQ, RB and UCHE busy, SP idle; metal-a730-phone/draw-1-netlog.txt)
        const a6xx_ztest_mode zmode = pass.depth == nullptr ? (g7 ? A6XX_LATE_Z : A6XX_EARLY_Z)
                                      : (!depthTest && !st.enabled) || (fs.hasKill && (draw.depth.write || stencilWrites)) || fs.depthRegid != kRegidNone
                                          ? A6XX_LATE_Z
                                          : A6XX_EARLY_Z;
        const uint32_t depthCntl = pass.depth == nullptr ? 0u
                                   : (depthTest ? A6XX_RB_DEPTH_CNTL_Z_TEST_ENABLE | A6XX_RB_DEPTH_CNTL_Z_READ_ENABLE : 0u) |
                                         (depthTest && draw.depth.write ? A6XX_RB_DEPTH_CNTL_Z_WRITE_ENABLE : 0u) |
                                         A6XX_RB_DEPTH_CNTL_ZFUNC(adreno_compare_func(draw.depth.compare));
        // (A7XX: RB_DEPTH_CNTL's Z_CLAMP_ENABLE always, as fd6_zsa.cc sets it there)
        regs(sDraw, REG_A6XX_RB_DEPTH_PLANE_CNTL,
             {A6XX_RB_DEPTH_PLANE_CNTL_Z_MODE(zmode), depthCntl | (g7 ? A6XX_RB_DEPTH_CNTL_Z_CLAMP_ENABLE : 0u)});   // ..., RB_DEPTH_CNTL
        regs(sDraw, REG_A6XX_GRAS_SU_DEPTH_CNTL, {depthTest && pass.depth != nullptr ? A6XX_GRAS_SU_DEPTH_CNTL_Z_TEST_ENABLE : 0u,
                                                  st.enabled ? A6XX_GRAS_SU_STENCIL_CNTL_STENCIL_ENABLE : 0u});   // ..., GRAS_SU_STENCIL_CNTL
        reg(sDraw, REG_A6XX_GRAS_SU_DEPTH_PLANE_CNTL, A6XX_GRAS_SU_DEPTH_PLANE_CNTL_Z_MODE(zmode));
        // the stencil test (tu6_emit_stencil_*, tu_pipeline.cc: both faces enabled and read, each face's function and
        // three operations; the references, read masks and write masks front | back << 8)
        if (st.enabled) {
            const StencilFace &f = st.front, &bk = st.back;
            reg(sDraw, REG_A6XX_RB_STENCIL_CONTROL,
                A6XX_RB_STENCIL_CONTROL_STENCIL_ENABLE | A6XX_RB_STENCIL_CONTROL_STENCIL_ENABLE_BF | A6XX_RB_STENCIL_CONTROL_STENCIL_READ |
                    A6XX_RB_STENCIL_CONTROL_FUNC(adreno_compare_func(f.compare)) | A6XX_RB_STENCIL_CONTROL_FAIL(adreno_stencil_op(f.stencilFail)) |
                    A6XX_RB_STENCIL_CONTROL_ZPASS(adreno_stencil_op(f.pass)) | A6XX_RB_STENCIL_CONTROL_ZFAIL(adreno_stencil_op(f.depthFail)) |
                    A6XX_RB_STENCIL_CONTROL_FUNC_BF(adreno_compare_func(bk.compare)) | A6XX_RB_STENCIL_CONTROL_FAIL_BF(adreno_stencil_op(bk.stencilFail)) |
                    A6XX_RB_STENCIL_CONTROL_ZPASS_BF(adreno_stencil_op(bk.pass)) | A6XX_RB_STENCIL_CONTROL_ZFAIL_BF(adreno_stencil_op(bk.depthFail)));
            regs(sDraw, REG_A6XX_RB_STENCILREF, {(st.frontReference & 0xffu) | (st.backReference & 0xffu) << 8, (f.readMask & 0xffu) | (bk.readMask & 0xffu) << 8,
                                                  (f.writeMask & 0xffu) | (bk.writeMask & 0xffu) << 8});
        } else {
            reg(sDraw, REG_A6XX_RB_STENCIL_CONTROL, 0);
            regs(sDraw, REG_A6XX_RB_STENCILREF, {0, 0, 0});   // ..., RB_STENCILMASK, RB_STENCILWRMASK
        }
        regs(sDraw, REG_A6XX_RB_Z_BOUNDS_MIN, {fui(0.0f), fui(1.0f)});
    }
    // 18. the draw (r3d_run, tu_clear_blit.cc:1661-1670; tu_CmdDraw :6209-6227; fd6 draw_emit, fd6_draw.cc:170-180):
    // CP_DRAW_INDX_OFFSET's 3-word form, the indices generated (AUTO_INDEX), IGNORE_VISIBILITY as r3d (the pipelines'
    // USE_VISIBILITY under visCullUse: with CP_SET_VISIBILITY_OVERRIDE 1 either should draw; unmeasured), one instance
    // An indexed draw is the 7-word form (tu_CmdDrawIndexed, :6291-6297): DI_SRC_SEL_DMA with the index size, the
    // instances, the index count, FIRST_INDX 0 (the offset is in the base), the index buffer's address past the offset,
    // and MAX_INDICES, how many indices it holds from there (the CP reads none past it)
    // an occlusion query (turnip's emit_begin_occlusion_query, A6XX path): the word zeroed when the encoder first counts
    // into it, then the running sample count's snapshot before the draw; after it the second snapshot, a wait for both
    // to land, and the word += end - begin
    // --- the groups (StateGroups): the pipeline's put in memory if made at this draw, the draw's own in its table past
    // the constant copies (the command buffer's memory when it does not fit there), and CP_SET_DRAW_STATE naming them
    // in ascending ID. The draw's group is DIRTY always, as turnip's TU_DRAW_STATE_DESC_SETS_LOAD is: it loads the
    // descriptors, whatever its address.
    if (grouped) {
        if (build) {
            std::vector<uint32_t> all;
            uint32_t at[ProgramMemo::kPipelineGroups];
            for (uint32_t i = 0; i < ProgramMemo::kPipelineGroups; i++) {
                at[i] = uint32_t(all.size());
                pipeCount[i] = uint32_t(tPipe[i].size());
                all.insert(all.end(), tPipe[i].words().begin(), tPipe[i].words().end());
            }
            uint64_t base = 0;
            if (!groups->persist(all.data(), uint32_t(all.size()), &base, &pipeHolder, why)) {
                return false;
            }
            if (drawprof::on) drawprof::groupSetsMade++;
            auto set = std::make_unique<ProgramMemo::GroupSet>();
            set->key = tPipeKey;
            set->holder = pipeHolder;
            for (uint32_t i = 0; i < ProgramMemo::kPipelineGroups; i++) {
                pipeAddress[i] = base + 4ull * at[i];
                set->address[i] = pipeAddress[i];
                set->count[i] = pipeCount[i];
            }
            std::lock_guard<std::mutex> g(program.memo->lock);
            // (in place of one of the same key whose memory has gone; else a new one, or past kMaxGroupSets in place of
            // the oldest -- whose blocks live on in the command buffers that named them)
            auto& sets = program.memo->groupSets;
            auto same = std::find_if(sets.begin(), sets.end(), [&](const std::unique_ptr<ProgramMemo::GroupSet>& s) { return s->key == set->key; });
            if (same != sets.end()) {
                *same = std::move(set);
            } else if (sets.size() < ProgramMemo::kMaxGroupSets) {
                sets.push_back(std::move(set));
            } else {
                sets[program.memo->nextGroupSet++ % ProgramMemo::kMaxGroupSets] = std::move(set);
            }
        }
        groups->use(pipeHolder);
        const uint32_t drawCount = uint32_t(tDrawGroup.size());
        uint64_t drawAddress = 0;
        const uint32_t groupAt = (std::max(copyAt, groups->tableFrom) + 15u) & ~15u;
        groups->tableEnd = 0;
        if (drawCount != 0 && groupAt + 4ull * drawCount <= kConstCopyEnd) {
            memcpy(tableCpu + groupAt, tDrawGroup.words().data(), 4ull * drawCount);
            drawAddress = table + groupAt;
            groups->tableEnd = groupAt + 4 * drawCount;
        } else if (drawCount != 0 && !groups->place(tDrawGroup.words().data(), drawCount, &drawAddress, why)) {
            return false;
        }
        const bool dirty = groups->dirtyAll || gDrawState == 2;
        uint32_t ds[3 * (ProgramMemo::kPipelineGroups + 1)];
        uint32_t k = 0;
        auto entry = [&](uint32_t id, uint32_t count, uint64_t address, uint32_t modes, bool dirtyIt) {
            if (count == 0) {
                // (an empty group taken out, as tu_cs_emit_draw_state does for a state of no words)
                ds[k++] = setDrawState0(0, CP_SET_DRAW_STATE__0_DISABLE, id);
                ds[k++] = 0;
                ds[k++] = 0;
                return;
            }
            ds[k++] = setDrawState0(count, modes | (dirtyIt ? CP_SET_DRAW_STATE__0_DIRTY : 0u), id);
            ds[k++] = uint32_t(address);
            ds[k++] = uint32_t(address >> 32);
        };
        for (uint32_t i = 0; i < ProgramMemo::kPipelineGroups; i++) {
            if (kGroupId[i] > kDrawGroupId) break;
            entry(kGroupId[i], pipeCount[i], pipeAddress[i], kGroupModes[i], dirty || kGroupAlwaysDirty[i]);
        }
        entry(kDrawGroupId, drawCount, drawAddress, kAllModes, true);
        for (uint32_t i = 0; i < ProgramMemo::kPipelineGroups; i++) {
            if (kGroupId[i] > kDrawGroupId) entry(kGroupId[i], pipeCount[i], pipeAddress[i], kGroupModes[i], dirty || kGroupAlwaysDirty[i]);
        }
        stream.packet(CP_SET_DRAW_STATE, ds, k);
    }
    crumb(stream, kTraceState);
    const bool counting = draw.visibilityMode != 0;
    const uint64_t snapshots = table + kTableVisibilityAt;
    uint64_t result = 0;
    if (counting) {
        result = draw.visibility->gpuAddress() + draw.visibilityOffset;
        if (draw.visibilityReset) {
            uint32_t w[4] = {uint32_t(result), uint32_t(result >> 32), 0, 0};
            stream.packet(pm4::kMemWrite, w, 4);
        }
        reg(stream, REG_A6XX_RB_SAMPLE_COUNT_CONTROL, A6XX_RB_SAMPLE_COUNT_CONTROL_COPY);
        reg64(stream, REG_A6XX_RB_SAMPLE_COUNT_ADDR, snapshots);
        event(stream, ZPASS_DONE);
        // (A7XX gen1, the A730, has no CP_EVENT_WRITE7 sample-count write: turnip takes the A6XX's path and follows each
        // ZPASS_DONE with a CCU_CLEAN_DEPTH, "copied from blob's cmdstream" (tu_query_pool.cc); gen7::event maps it)
        if (stream.gen7()) event(stream, PC_CCU_FLUSH_DEPTH_TS);
    }
    if (indirect) {
        // tu_CmdDrawIndirect / tu_CmdDrawIndexedIndirect (tu_cmd_buffer.cc:6385-6423): one draw, the CP reading its
        // words, setting VFD_INDEX_OFFSET and VFD_INSTANCE_START_OFFSET, and writing the VS's params at DST_OFF
        const uint64_t args = draw.indirect->gpuAddress() + draw.indirectOffset;
        const uint32_t dstOff = vs.k.driverParamsOffsetVec4 > 0 ? uint32_t(vs.k.driverParamsOffsetVec4) : 0;
        if (draw.indexBuffer != nullptr) {
            const uint64_t base = draw.indexBuffer->gpuAddress() + draw.indexOffset;
            uint32_t w[9] = {drawIndxOffset0(prim, DI_SRC_SEL_DMA, o.visCullUse ? USE_VISIBILITY : IGNORE_VISIBILITY) |
                                 CP_DRAW_INDX_OFFSET_0_INDEX_SIZE(draw.indexType == 0 ? INDEX4_SIZE_16_BIT : INDEX4_SIZE_32_BIT),
                             drawIndirectMulti1(INDIRECT_OP_INDEXED, dstOff), 1, uint32_t(base), uint32_t(base >> 32), uint32_t(maxIndices),
                             uint32_t(args), uint32_t(args >> 32), 20};
            stream.packet(CP_DRAW_INDIRECT_MULTI, w, 9);
        } else {
            uint32_t w[6] = {drawIndxOffset0(prim, DI_SRC_SEL_AUTO_INDEX, o.visCullUse ? USE_VISIBILITY : IGNORE_VISIBILITY),
                             drawIndirectMulti1(INDIRECT_OP_NORMAL, dstOff), 1, uint32_t(args), uint32_t(args >> 32), 16};
            stream.packet(CP_DRAW_INDIRECT_MULTI, w, 6);
        }
    } else if (draw.indexBuffer != nullptr) {
        const uint64_t base = draw.indexBuffer->gpuAddress() + draw.indexOffset;
        uint32_t w[7] = {drawIndxOffset0(prim, DI_SRC_SEL_DMA, o.visCullUse ? USE_VISIBILITY : IGNORE_VISIBILITY) |
                             CP_DRAW_INDX_OFFSET_0_INDEX_SIZE(draw.indexType == 0 ? INDEX4_SIZE_16_BIT : INDEX4_SIZE_32_BIT),
                         draw.instanceCount, draw.vertexCount, 0, uint32_t(base), uint32_t(base >> 32), uint32_t(maxIndices)};
        stream.packet(CP_DRAW_INDX_OFFSET, w, 7);
    } else {
        uint32_t w[3] = {drawIndxOffset0(prim, DI_SRC_SEL_AUTO_INDEX, o.visCullUse ? USE_VISIBILITY : IGNORE_VISIBILITY), draw.instanceCount, draw.vertexCount};
        stream.packet(CP_DRAW_INDX_OFFSET, w, 3);
    }
    crumb(stream, kTraceDrawn);
    if (counting) {
        // ZPASS_DONE's copy lands when the RB has it, not when the CP moves on: the end word is set to all ones first and
        // waited on until it is something else, as turnip does, before the CP reads it (on the phone, without that wait
        // every result came out as the count plus one and the same 0x204cc00e78bf7385)
        const uint64_t end = snapshots + kVisibilityEndAt;
        uint32_t ones[4] = {uint32_t(end), uint32_t(end >> 32), ~0u, ~0u};
        stream.packet(pm4::kMemWrite, ones, 4);
        stream.packet(pm4::kWaitMemWrites, nullptr, 0);
        reg(stream, REG_A6XX_RB_SAMPLE_COUNT_CONTROL, A6XX_RB_SAMPLE_COUNT_CONTROL_COPY);
        reg64(stream, REG_A6XX_RB_SAMPLE_COUNT_ADDR, end);
        event(stream, ZPASS_DONE);
        if (stream.gen7()) event(stream, PC_CCU_FLUSH_DEPTH_TS);
        waitForWordNot(stream, end, ~0u);
        uint32_t w[9] = {CP_MEM_TO_MEM_0_DOUBLE | CP_MEM_TO_MEM_0_NEG_C, uint32_t(result), uint32_t(result >> 32), uint32_t(result), uint32_t(result >> 32),
                         uint32_t(end), uint32_t(end >> 32), uint32_t(snapshots), uint32_t(snapshots >> 32)};
        stream.packet(CP_MEM_TO_MEM, w, 9);
        stream.packet(pm4::kWaitMemWrites, nullptr, 0);
    }
    if (whole) {
        passTail(stream, table, o, pass.depth != nullptr);
    }
    clock.mark(drawprof::kEmit);
    return true;
}
}  // namespace

bool encode(pm4::Stream& stream, const Program& program, const RenderPass& pass, const Draw& draw, const Bindings& vsBindings,
            const Bindings& fsBindings, uint64_t vsProgram, uint64_t fsProgram, uint64_t table, uint8_t* tableCpu, std::string* why,
            const Options& o) {
    return encodeDraw(stream, program, pass, draw, vsBindings, fsBindings, vsProgram, fsProgram, table, tableCpu, why, o, true);
}

bool encodeInPass(pm4::Stream& stream, const Program& program, const RenderPass& pass, const Draw& draw, const Bindings& vsBindings,
                  const Bindings& fsBindings, uint64_t vsProgram, uint64_t fsProgram, uint64_t table, uint8_t* tableCpu, std::string* why,
                  const Options& o, const GmemPlan* gmem, bool afterFetch, StateGroups* groups) {
    return encodeDraw(stream, program, pass, draw, vsBindings, fsBindings, vsProgram, fsProgram, table, tableCpu, why, o, false, gmem, afterFetch, groups);
}

void encodeHwInit(pm4::Stream& stream, uint64_t borderColors) {
    if (stream.gen7()) {
        crumb(stream, kTraceEntry);
        command1(stream, CP_SET_MODE, 0);
        crumb(stream, kTraceSetMode);
        gen7::batchStart(stream);
        crumb(stream, kTraceGen7Start);
        gen7::drawStatic(stream, borderColors, gA730Trace);
        crumb(stream, kTraceBatchStart);
        return;
    }
    command1(stream, CP_SET_MODE, 0);
    event(stream, PC_CCU_INVALIDATE_COLOR);
    event(stream, PC_CCU_INVALIDATE_DEPTH);
    event(stream, CACHE_INVALIDATE);
    reg(stream, REG_A6XX_HLSQ_INVALIDATE_CMD, hlsqInvalidateCmdAll());
    stream.waitForIdle();
    for (const RegWrite& w : kStaticState) reg(stream, w.reg, w.value);
    {
        uint32_t w[3] = {setDrawState0(0, CP_SET_DRAW_STATE__0_DISABLE_ALL_GROUPS, 0), 0, 0};
        stream.packet(CP_SET_DRAW_STATE, w, 3);
    }
    for (const RegWrite& w : kStaticStateAfterDrawState) reg(stream, w.reg, w.value);
    for (uint32_t i = 0; i < kVfdFetchCount; i++) reg(stream, vfdFetchSize(i), 0);
    reg64(stream, REG_A6XX_SP_TP_BORDER_COLOR_BASE_ADDR, borderColors);
    reg64(stream, REG_A6XX_SP_PS_TP_BORDER_COLOR_BASE_ADDR, borderColors);
    for (const RegWrite& w : kStaticStateTail) reg(stream, w.reg, w.value);
    stream.waitForIdle();
    reg(stream, REG_A6XX_RB_CCU_CNTL, rbCcuCntlSysmem());
}

bool encodeBegin(pm4::Stream& stream, const RenderPass& pass, uint64_t table, uint8_t* tableCpu, std::string* why, const Options& o, uint32_t skipClears,
                 bool skipPassBegin) {
    if (!checkTarget(pass, why)) {
        return false;
    }
    ClearWords clears[kMaxColorOutputs];
    if (!clearsOf(pass, clears, why)) {
        return false;
    }
    tableStart(tableCpu, o.batchStart);
    passStart(stream, windowOf(pass).first, windowOf(pass).second, table, o, !skipPassBegin);
    if (stream.gen7() && !o.batchStart && !skipPassBegin) {
        bool anyClear = (pass.depth != nullptr && pass.depthLoad == LoadAction::kClear) ||
                        (pass.stencil != nullptr && pass.stencilLoad == LoadAction::kClear);
        for (uint32_t i = 0; !anyClear && i < kMaxColorOutputs; i++) {
            const Attachment a = attachmentOf(pass, i);
            if (a.texture != nullptr && a.load == LoadAction::kClear && ((skipClears >> i) & 1) == 0) anyClear = true;
        }
        if (anyClear) reg(stream, REG_A6XX_SP_FS_CTRL_REG0, 0);
    }
    clearAll(stream, pass, clears, table, skipClears);
    zsClears(stream, pass, table, skipClears);
    crumb(stream, kTraceClears);
    return true;
}
void setA730Trace(uint64_t address) { gA730Trace = address; }

void encodeEnd(pm4::Stream& stream, const RenderPass& pass, uint64_t table, const Options& o) { passTail(stream, table, o, pass.depth != nullptr); }

namespace {
uint32_t alignUp(uint32_t v, uint32_t a) { return (v + a - 1) / a * a; }
uint32_t divUp(uint32_t v, uint32_t d) { return (v + d - 1) / d; }
}  // namespace

bool gmemPlan(const RenderPass& pass, GmemPlan* plan, std::string* why, uint32_t likely, uint32_t chip, bool square) {
    const ChipInfo* c = chipInfo(chip);
    if (c == nullptr) return refuse(why, "no GMEM facts for this chip");
    const uint32_t colorOffset = gmemCcuColorOffset(*c);
    likely |= 1u;   // (attachment 0: every pass draws into it)
    if (pass.color0 == nullptr) {
        return refuse(why, "a pass without colour attachment 0: sysmem");
    }
    const auto [W, H] = windowOf(pass);
    if (W == 0 || H == 0 || W > 0x3fff || H > 0x3fff) return refuse(why, "an empty or oversized window");
    const uint32_t S = pass.color0->samples();
    if (S != 1 && S != 2 && S != 4) return refuse(why, "colour attachment 0 of " + n(S) + " samples: 1, 2 or 4 in GMEM");
    // The depth (and stencil) in the bins alone: neither loaded from memory nor stored into it, as Maps' memoryless
    // 4x Depth32Float_Stencil8 is drawn -- the load and store of depth through the event blit are not what the phone's
    // GMEM test has measured, so a pass that keeps its depth stays in sysmem
    if (pass.depth != nullptr) {
        const Texture& d = *pass.depth;
        const std::string which = std::string("the depth attachment (") + d.info().name + " " + n(d.width()) + "x" + n(d.height()) + ")";
        if (!d.info().depth || d.samples() != S || pass.depthLevel != 0 || pass.depthSlice != 0 || d.width() != W || d.height() != H) {
            return refuse(why, which + ": GMEM takes a depth texture of the pass's samples and window, level and slice 0");
        }
        if (pass.depthLoad == LoadAction::kLoad || pass.depthStore != StoreAction::kDontCare) {
            return refuse(why, which + " loaded or stored: GMEM keeps a depth in the bins alone (DontCare or Clear, then DontCare)");
        }
    }
    if (pass.stencil != nullptr && (pass.stencil != pass.depth || pass.stencilLoad == LoadAction::kLoad || pass.stencilStore != StoreAction::kDontCare)) {
        return refuse(why, "the stencil attachment loaded or stored, or not the depth texture's S8 plane: GMEM keeps a stencil in the bins alone");
    }
    uint32_t bytes = 0;   // a pixel's, every attachment's together
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        if (a.texture == nullptr) continue;
        const Texture& t = *a.texture;
        const FormatInfo& f = t.info();
        const std::string which = "colour attachment " + n(i) + " (" + f.name + " " + n(t.width()) + "x" + n(t.height()) + ")";
        // (the formats the phone's GMEM test draws; another size or class is left in sysmem until one does)
        if (t.samples() != S || f.depth || f.twoPlane || f.blockW != 1 || f.blockH != 1 || f.pvrtcBpp != 0 ||
            (f.bytesPerPixel != 4 && f.bytesPerPixel != 8) || f.element != kElemFloat) {
            return refuse(why, which + ": GMEM takes 4- and 8-byte float formats of the pass's one sample count");
        }
        if (a.resolve != nullptr) {
            // the resolve is the store's event blit into it: one sample, the attachment's format and window, linear
            // (or UBWC, as a store into one is), rows with room for the granules as below
            const Texture& r = *a.resolve;
            const FormatInfo& rf = r.info();
            if (S == 1 || r.samples() != 1 || rf.fmt6 != f.fmt6 || rf.swap != f.swap || a.resolveLevel >= r.levels() ||
                r.level(a.resolveLevel).width != W || r.level(a.resolveLevel).height != H) {
                return refuse(why, which + ": its resolve is into a single-sample texture of its format and the window's size");
            }
            const TextureLevel RL = r.level(a.resolveLevel);
            const uint64_t rstart = r.levelAddress(a.resolveLevel) - r.buffer()->gpuAddress();
            if (RL.pitch < uint64_t(alignUp(W, kGmemAlignW)) * rf.bytesPerPixel || RL.pitch % 64 != 0 ||
                rstart + uint64_t(alignUp(H, kGmemAlignH)) * RL.pitch > r.buffer()->length()) {
                return refuse(why, which + ": its resolve texture's rows have no room for the event blit's granules past the edge");
            }
        }
        if (S != 1 && (a.load == LoadAction::kLoad || a.store == StoreAction::kStore) && t.compressed()) {
            return refuse(why, which + ": a compressed multisample attachment loaded or stored");
        }
        if (a.level >= t.levels()) return refuse(why, which + ": no such level");
        // (a compressed one is loaded and stored by the same event blit, told the UBWC layout: encodeGmem)
        const TextureLevel L = t.level(a.level);
        if (L.width != W || L.height != H) return refuse(why, which + ": not the window's size, " + n(W) + "x" + n(H));
        // The event blit moves whole 16 x 4 granules: past the right edge it reads and writes the row's padding, past
        // the bottom the rows after the last (turnip: tu_attachment_store_unaligned, "x2/y2 can be unaligned if equal
        // to the size of the image, since it will write into padding space"). What it stores there is what it
        // loaded, but both must lie inside the texture's buffer.
        const uint64_t base = t.levelAddress(a.level) + (a.slice != 0 ? uint64_t(a.slice) * t.sliceBytes() : 0);
        const uint64_t start = base - t.buffer()->gpuAddress();
        if (L.pitch < uint64_t(alignUp(W, kGmemAlignW)) * f.bytesPerPixel * S || L.pitch % 64 != 0 ||
            start + uint64_t(alignUp(H, kGmemAlignH)) * L.pitch > t.buffer()->length()) {
            return refuse(why, which + ": rows without room for the event blit's granules past the edge");
        }
        if ((likely >> i) & 1) bytes += f.bytesPerPixel * S;
    }
    // (the depth's 4 bytes a sample and the stencil's 1, after the colours, shared out by bytes as they are)
    const uint32_t depthBpp = pass.depth != nullptr ? 4 * S : 0, stencilBpp = pass.stencil != nullptr ? S : 0;
    bytes += depthBpp + stencilBpp;
    // GMEM below the colour cache in shares by bytes a pixel, each 16 KiB aligned (bins of whole 32 x 16 granules fit
    // their share whatever the bins' shape), among the likely attachments; an unlikely one has none (its base 0, inside
    // the bins: a stray write there would show, not hang the colour cache above them)
    GmemPlan p;
    p.chipId = chip;
    p.samples = S;
    uint32_t before = 0;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        if (a.texture == nullptr) continue;
        p.bpp[i] = a.texture->info().bytesPerPixel * S;
        if (((likely >> i) & 1) == 0) {
            p.unplanned |= 1u << i;
            continue;
        }
        p.base[i] = uint32_t(uint64_t(colorOffset) * before / bytes) & ~0x3fffu;
        before += p.bpp[i];
        p.room[i] = (uint32_t(uint64_t(colorOffset) * before / bytes) & ~0x3fffu) - p.base[i];
    }
    if (depthBpp != 0) {
        p.depthBpp = depthBpp;
        p.depthBase = uint32_t(uint64_t(colorOffset) * before / bytes) & ~0x3fffu;
        before += depthBpp;
        p.depthRoom = (uint32_t(uint64_t(colorOffset) * before / bytes) & ~0x3fffu) - p.depthBase;
    }
    if (stencilBpp != 0) {
        p.stencilBpp = stencilBpp;
        p.stencilBase = uint32_t(uint64_t(colorOffset) * before / bytes) & ~0x3fffu;
        before += stencilBpp;
        p.stencilRoom = (uint32_t(uint64_t(colorOffset) * before / bytes) & ~0x3fffu) - p.stencilBase;
    }
    const uint32_t whole[4] = {0, 0, W - 1, H - 1};
    p.square = square;
    if (!gmemTiles(&p, whole)) return refuse(why, "a bin too wide for GMEM");
    *plan = p;
    return true;
}

// the rows a bin BINW wide holds in every attachment's room, a multiple of kTileAlignH (below it: none fits)
static uint32_t binRows(const GmemPlan& p, const ChipInfo& c, uint32_t binW) {
    const uint32_t alignH = c.tileAlignH;
    uint32_t fit = c.tileMaxH;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if (p.bpp[i] != 0 && ((p.unplanned >> i) & 1) == 0) fit = std::min(fit, p.room[i] / (binW * p.bpp[i]) / alignH * alignH);
    }
    if (p.depthBpp != 0) fit = std::min(fit, p.depthRoom / (binW * p.depthBpp) / alignH * alignH);
    if (p.stencilBpp != 0) fit = std::min(fit, p.stencilRoom / (binW * p.stencilBpp) / alignH * alignH);
    return fit;
}

bool gmemTiles(GmemPlan* plan, const uint32_t area[4]) {
    const ChipInfo* c = chipInfo(plan->chipId);
    if (c == nullptr) return false;
    const uint32_t alignW = c->tileAlignW, alignH = c->tileAlignH;
    GmemPlan p = *plan;
    p.x0 = area[0] & ~(alignW - 1);
    p.y0 = area[1] & ~(alignH - 1);
    const uint32_t w = area[2] + 1 - p.x0, h = area[3] + 1 - p.y0;
    // The bin width is fixed once a plan has one: a framebuffer fetch's descriptor holds it as its pitch (encodeInPass,
    // written before the area was known), and a tile laid out narrower read through it as sheared rows (the screen in
    // stripes over two tile columns). Only the grid's corner, the columns, the rows and the bin height follow the area.
    if (p.binW == 0) {
        p.cols = divUp(alignUp(w, alignW), c->tileMaxW);
        p.binW = alignUp(divUp(w, p.cols), alignW);
        const uint32_t stripRows = binRows(p, *c, p.binW);
        // (square: of the bins GMEM holds -- each height a multiple of the chip's row alignment with the widest bin that
        // fits it -- the one closest to as tall as wide, as long as they stay within a quarter more than the strips', then
        // the columns balanced. Adding columns to the strips instead lost a bin's area to the rows' alignment: Maps' 832 x
        // 16 went to 416 x 32 and stopped there)
        const uint32_t most = stripRows >= alignH ? p.cols * divUp(h, stripRows) * 5 / 4 : 0;
        uint32_t bestW = 0;
        double bestSkew = 0;
        for (uint32_t bh = alignH; p.square && most != 0 && bh <= std::min(c->tileMaxH, alignUp(h, alignH)); bh += alignH) {
            uint32_t bw = std::min(c->tileMaxW, alignUp(w, alignW));
            for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
                if (p.bpp[i] != 0 && ((p.unplanned >> i) & 1) == 0) bw = std::min(bw, p.room[i] / (bh * p.bpp[i]));
            }
            if (p.depthBpp != 0) bw = std::min(bw, p.depthRoom / (bh * p.depthBpp));
            if (p.stencilBpp != 0) bw = std::min(bw, p.stencilRoom / (bh * p.stencilBpp));
            bw = bw / alignW * alignW;
            if (bw < alignW) break;
            if (divUp(w, bw) * divUp(h, bh) > most) continue;
            const double skew = std::fabs(std::log(double(bw) / double(bh)));
            if (bestW == 0 || skew < bestSkew) bestW = bw, bestSkew = skew;
        }
        if (bestW != 0) {
            p.cols = divUp(w, bestW);
            p.binW = alignUp(divUp(w, p.cols), alignW);
        }
    } else {
        p.cols = divUp(w, p.binW);
    }
    const uint32_t fit = binRows(p, *c, p.binW);
    if (fit < alignH) return false;
    p.rows = divUp(h, fit);
    p.binH = alignUp(divUp(h, p.rows), alignH);
    for (uint32_t k = 0; k < 4; k++) p.area[k] = area[k];
    *plan = p;
    return true;
}

bool gmemShare(GmemPlan* plan, uint32_t touched) {
    const ChipInfo* c = chipInfo(plan->chipId);
    if (c == nullptr) return false;
    const uint32_t top = gmemCcuColorOffset(*c) & ~0x3fffu;
    bool changed = false;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if (plan->bpp[i] == 0) continue;
        // (an unplanned one is untouched: a draw that needed it ended the pass before it, CommandBuffer::draw)
        if (((touched >> i) & 1) == 0 || ((plan->unplanned >> i) & 1) != 0) {
            plan->bpp[i] = 0;
            plan->room[i] = 0;
            changed = true;
            continue;
        }
        // (up to the next touched attachment's bin: the bases rise with the index, gmemPlan's shares in order, the depth's
        // and the stencil's after them all)
        uint32_t end = plan->depthBpp != 0 ? plan->depthBase : plan->stencilBpp != 0 ? plan->stencilBase : top;
        for (uint32_t j = i + 1; j < kMaxColorOutputs; j++) {
            if (plan->bpp[j] != 0 && ((touched >> j) & 1) != 0 && ((plan->unplanned >> j) & 1) == 0) {
                end = plan->base[j];
                break;
            }
        }
        if (end - plan->base[i] != plan->room[i]) changed = true;
        plan->room[i] = end - plan->base[i];
    }
    return changed;
}

uint64_t tuneKeyOf(const RenderPass& pass) {
    uint64_t k = 0xcbf29ce484222325ull;   // FNV-1a over the window and each attachment's format
    auto mix = [&](uint64_t v) {
        for (int i = 0; i < 8; i++) k = (k ^ ((v >> (8 * i)) & 0xff)) * 0x100000001b3ull;
    };
    const auto [W, H] = windowOf(pass);
    mix(uint64_t(W) << 32 | H);
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const Attachment a = attachmentOf(pass, i);
        mix(a.texture != nullptr ? uint64_t(a.texture->format()) + 1 : 0);
    }
    return k | 1;   // (never 0, which says "not tuned")
}

bool gmemClearWords(const FormatInfo& f, const double rgba[4], uint32_t out[4]) {
    out[0] = out[1] = out[2] = out[3] = 0;
    for (int c = 0; c < 4; c++) {
        if (!finite(rgba[c])) return false;
    }
    if (f.fmt6 == FMT6_8_8_8_8_UNORM && f.bytesPerPixel == 4 && f.element == kElemFloat) {
        for (int c = 0; c < 4; c++) {
            const double v = f.srgb && c < 3 ? linearToSrgb(float(rgba[c])) : rgba[c];
            out[0] |= unorm8Of(float(v)) << (8 * c);
        }
        return true;
    }
    if (f.fmt6 == FMT6_16_16_16_16_FLOAT && f.bytesPerPixel == 8) {
        out[0] = halfOf(float(rgba[0])) | halfOf(float(rgba[1])) << 16;
        out[1] = halfOf(float(rgba[2])) | halfOf(float(rgba[3])) << 16;
        return true;
    }
    return false;
}

bool drawArea(const RenderPass& pass, const Draw& draw, uint32_t area[4]) {
    const auto [W, H] = windowOf(pass);
    const Viewport& vp = draw.viewport;
    if (!finite(vp.x) || !finite(vp.y) || !finite(vp.width) || !finite(vp.height) || !(vp.width > 0.0) || !(vp.height > 0.0) || vp.x >= double(W) ||
        vp.y >= double(H) || vp.x + vp.width <= 0.0 || vp.y + vp.height <= 0.0) {
        return false;
    }
    uint32_t x0 = uint32_t(std::max(0.0, std::floor(vp.x))), y0 = uint32_t(std::max(0.0, std::floor(vp.y)));
    uint32_t x1 = std::min(W, uint32_t(std::ceil(vp.x + vp.width))) - 1, y1 = std::min(H, uint32_t(std::ceil(vp.y + vp.height))) - 1;
    const Scissor& sc = draw.scissor;
    if (sc.width != 0) {
        if (sc.height == 0 || uint64_t(sc.x) + sc.width > W || uint64_t(sc.y) + sc.height > H) return false;
        x0 = std::max(x0, sc.x);
        y0 = std::max(y0, sc.y);
        x1 = std::min(x1, sc.x + sc.width - 1);
        y1 = std::min(y1, sc.y + sc.height - 1);
    }
    if (x0 > x1 || y0 > y1) return false;
    area[0] = x0, area[1] = y0, area[2] = x1, area[3] = y1;
    return true;
}

uint32_t gmemNeeds(const Program& program, const RenderPass& pass) {
    uint32_t mask = drawnAttachments(program, pass);
    for (uint32_t i = 0; i < kMaxDrawTextureSlots && i < program.fs.k.numTextureSlots; i++) {
        if (program.fs.k.textures[i].fbTarget != 0) mask |= 1u << (program.fs.k.textures[i].fbTarget - 1u);
    }
    return mask;
}

uint32_t drawnAttachments(const Program& program, const RenderPass& pass) {
    uint32_t mask = 0;
    for (uint32_t i = 0; i < kMaxColorOutputs && i < program.fs.numColorOutputs; i++) {
        if (i == 1 && program.fs.dualSrcBlend) continue;   // (the blend's second source, not attachment 1)
        const ColorBlend& cb = i == 0 ? program.blend : program.moreBlend[i - 1];
        if (program.fs.colorRegid[i] != kRegidNone && attachmentOf(pass, i).texture != nullptr && (cb.writeMask & 0xf) != 0) mask |= 1u << i;
    }
    return mask;
}

bool gmemDrawOk(const Program& program, const RenderPass& pass, const Draw& draw, const Bindings& vsBindings, const Bindings& fsBindings, std::string* why) {
    if ((program.vs.k.numSsbos != 0 && (program.ssboWrites & 1)) || (program.fs.k.numSsbos != 0 && (program.ssboWrites & 2))) {
        return refuse(why, "a stage that writes its device buffers: replayed per tile it would write them per tile");
    }
    for (const Stage* s : {&program.vs, &program.fs}) {
        for (uint32_t i = 0; i < kMaxDrawTextureSlots && i < s->k.numTextureSlots; i++) {
            if (s->k.textures[i].kind == kTexImage) return refuse(why, "a stage that writes a texture");
        }
    }
    if (draw.visibilityMode != 0) return refuse(why, "a visibility result: the tiles would count each sample once a tile");
    for (const Bindings* b : {&vsBindings, &fsBindings}) {
        for (const Texture* t : b->textures) {
            // (a draw sampling what the pass draws into reads memory, which in GMEM holds the target as it was before the pass)
            for (uint32_t i = 0; t != nullptr && i < kMaxColorOutputs; i++) {
                if (attachmentOf(pass, i).texture != nullptr && t->buffer() == attachmentOf(pass, i).texture->buffer()) {
                    return refuse(why, "a texture over colour attachment " + n(i) + "'s memory");
                }
            }
        }
    }
    return true;
}

// A header of a stream this driver wrote itself (pm4::Stream), read back: its parity is right by construction, so not
// checked -- pm4::decode's checks, out of line, were a tenth of encoding a draw, read for every packet of every draw
// two or three times over (appendGrouped, appendDeduped, appendStream)
static inline pm4::Header ownHeader(uint32_t word) {
    pm4::Header h;
    if ((word >> 28) == 4) {
        h.kind = pm4::Header::kRegisters;
        h.count = word & 0x7f;
        h.reg = (word >> 8) & 0x3ffff;
    } else {
        h.kind = pm4::Header::kCommand;
        h.count = word & 0x3fff;
        h.opcode = (word >> 16) & 0x7f;
    }
    return h;
}

// BODY's packets onto STREAM behind a CP_COND_REG_EXEC: they run only if the predicate the last CP_REG_TEST set holds
// (turnip's tu_cond_exec_start and tu_cond_exec_end around a load's or a store's blit)
static void condExec(pm4::Stream& stream, const pm4::Stream& body) {
    const std::vector<uint32_t>& w = body.words();
    if (w.empty()) return;
    const uint32_t c[2] = {kCondRegExecPredTest, uint32_t(w.size())};
    stream.packet(CP_COND_REG_EXEC, c, 2);
    for (size_t i = 0; i < w.size();) {
        const pm4::Header h = ownHeader(w[i]);
        if (h.kind == pm4::Header::kRegisters) {
            stream.registers(h.reg, &w[i + 1], h.count);
        } else {
            stream.packet(h.opcode, h.count ? &w[i + 1] : nullptr, h.count);
        }
        i += 1 + h.count;
    }
}

void encodeGmem(pm4::Stream& stream, const RenderPass& pass, const GmemPlan& plan, const std::vector<std::pair<uint64_t, uint32_t>>& bodies,
                uint64_t table, const Options& o, uint32_t load, uint32_t store, bool fetch, uint32_t clear, const uint32_t (*clearWords)[4], uint64_t vsc,
                bool cleanColor, bool cleanDepth, bool cheapBreak, uint32_t resolve) {
    const auto [W, H] = windowOf(pass);
    const bool g7 = stream.gen7();
    if (g7) {
        // The A730 (freedreno's FD730 stream under the drm-shim, device-info/2026-11-28-a730-gmem): what the sysmem CCU
        // holds cleaned and dropped before the colour cache moves (tu_emit_cache_flush_ccu, sysmem to GMEM: the colour
        // cache's old place, GMEM's middle, is a bin now), then RB_CCU_CNTL2's GMEM split -- the colour cache shrunk to
        // an eighth at GMEM's end, 0xfc600000 -- and the A7XX's tile registers (tu7_emit_tile_render_begin_regs,
        // fd7_emit_static_binning_regs): RB_UNKNOWN_8812 0 (the buffers in GMEM), RB_UNKNOWN_8E06 0, GRAS_UNKNOWN_8007 0,
        // GRAS_UNKNOWN_8110 2, RB_UNKNOWN_8E09 4, RB_BLIT_CLEAR_MODE GMEM for the event blits. No WFI: RB_CCU_CNTL2 is
        // pipelined (tu_emit_cache_flush_ccu, A7XX).
        if (cleanColor) event(stream, PC_CCU_FLUSH_COLOR_TS);
        if (cleanDepth) event(stream, PC_CCU_FLUSH_DEPTH_TS);
        if (!cheapBreak) stream.waitForIdle();
        event(stream, PC_CCU_INVALIDATE_COLOR);
        event(stream, PC_CCU_INVALIDATE_DEPTH);
        gen7::raw(stream, gen7::REG_A7XX_RB_CCU_CNTL2, gen7::rbCcuCntl2(kChipA730, true));
        gen7::tileRegisters(stream, true);
    } else {
        // the colour cache out of the tiles' way (it is not pipelined: after a WFI, as the sysmem value is written)
        stream.waitForIdle();
        reg(stream, REG_A6XX_RB_CCU_CNTL, rbCcuCntlGmem());
    }
    // the event blit's state common to every load and store (event_blit_setup): over the render area in granules
    // (tu6_emit_blit_scissor with align), single-sampled
    const uint32_t bx1 = std::min(alignUp(plan.area[2] + 1, kGmemAlignW), alignUp(W, kGmemAlignW)) - 1;
    const uint32_t by1 = std::min(alignUp(plan.area[3] + 1, kGmemAlignH), alignUp(H, kGmemAlignH)) - 1;
    regs(stream, REG_A6XX_RB_BLIT_SCISSOR_TL, {regXY(plan.area[0] & ~(kGmemAlignW - 1), plan.area[1] & ~(kGmemAlignH - 1)), regXY(bx1, by1)});
    // (the bins' sample count, every attachment's: event_blit_setup's RB_BLIT_GMEM_MSAA_CNTL. A destination of as many
    // samples is loaded and stored sample for sample, one of one sample is the resolve -- each pixel's samples averaged)
    const a3xx_msaa_samples gmemSamples = plan.samples == 4 ? MSAA_FOUR : plan.samples == 2 ? MSAA_TWO : MSAA_ONE;
    reg(stream, REG_A6XX_RB_BLIT_GMEM_MSAA_CNTL, A6XX_RB_BLIT_GMEM_MSAA_CNTL_SAMPLES(gmemSamples));
    reg(stream, REG_A6XX_RB_UNKNOWN_88D0, 0);
    // one attachment's load or store (event_blit_run): its memory as the destination, its bin where RB_MRT's BASE_GMEM
    // puts it (plan.base, which the draws were given) -- or, RESOLVING, its resolveTexture's memory, of one sample
    auto blitInto = [&](pm4::Stream& stream, uint32_t i, a6xx_blit_event_type type, bool resolving = false) {
        const Attachment a = attachmentOf(pass, i);
        const Texture& t = resolving ? *a.resolve : *a.texture;
        const uint32_t level = resolving ? a.resolveLevel : a.level, slice = resolving ? 0 : a.slice;
        const FormatInfo& f = t.info();
        const uint64_t base = t.levelAddress(level) + (slice != 0 ? uint64_t(slice) * t.sliceBytes() : 0);
        const uint32_t samples = t.samples() == 4 ? A6XX_RB_BLIT_DST_INFO_SAMPLES(MSAA_FOUR) : t.samples() == 2 ? A6XX_RB_BLIT_DST_INFO_SAMPLES(MSAA_TWO) : 0u;
        if (t.compressed()) {
            // A UBWC attachment: the destination as fdl6_view_init gives it for a blit (RB_BLIT_DST_INFO: TILE6_3, the
            // tiled layout's WZYX, FLAGS) and its flag buffer in RB_BLIT_FLAG_DST, the address and FLAG_BUFFER_PITCH's
            // pitch and layer -- turnip's event_blit_run (tu_clear_blit.cc:1990-1995) for the load and the store alike.
            // The store compresses the bin's granules into memory, the load decompresses them into the bin.
            regs(stream, REG_A6XX_RB_BLIT_DST_INFO, {rbBlitDstInfo(colorFmt(f), TILE6_3, WZYX) | A6XX_RB_BLIT_DST_INFO_FLAGS | samples, uint32_t(base),
                                                     uint32_t(base >> 32), uint32_t(t.level(level).pitch) >> 6});
            regs(stream, REG_A6XX_RB_BLIT_FLAG_DST, {uint32_t(t.flagAddress()), uint32_t(t.flagAddress() >> 32),
                                                     A6XX_RB_BLIT_FLAG_DST_PITCH_PITCH(t.flagPitch()) | A6XX_RB_BLIT_FLAG_DST_PITCH_ARRAY_PITCH(t.flagLayerSize() >> 2)});
        } else {
            regs(stream, REG_A6XX_RB_BLIT_DST_INFO,
                 {rbBlitDstInfo(colorFmt(f), TILE6_LINEAR, f.swap) | samples, uint32_t(base), uint32_t(base >> 32), uint32_t(t.level(level).pitch) >> 6});
            regs(stream, REG_A6XX_RB_BLIT_FLAG_DST, {0, 0, 0});
        }
        reg(stream, REG_A6XX_RB_BLIT_BASE_GMEM, plan.base[i]);
        reg(stream, REG_A6XX_RB_BLIT_INFO, rbBlitInfo(type, false));
        event(stream, BLIT);
    };
    // (the A7XX's bin control has no BUFFERS_LOCATION -- RB_UNKNOWN_8812 says it -- and freedreno's FD730 tiles take
    // LRZ feedback EARLY_LRZ_LATE_Z without FORCE_LRZ_WRITE_DIS: 0x02002a18 for 768 x 672 bins)
    const uint32_t bin = g7 ? binControl(RENDERING_PASS, BUFFERS_IN_GMEM, LRZ_FEEDBACK_EARLY_LRZ_LATE_Z, plan.binW, plan.binH)
                            : binControlGmem(o.binControlLrzFeedback, plan.binW, plan.binH);
    auto blit = [&](uint32_t i, a6xx_blit_event_type type, bool resolving = false) { blitInto(stream, i, type, resolving); };
    // The pipes: as fd's gmem layout groups bins (freedreno_gmem.c: tpp_y up by 2 until the rows fit the pipes, then
    // tpp_x up by 1), and each tile's place in its pipe the order the tiles are drawn in
    uint32_t tppX = 1, tppY = 1;
    while (divUp(plan.rows, tppY) > kNumVscPipes) tppY += 2;
    while (divUp(plan.rows, tppY) * divUp(plan.cols, tppX) > kNumVscPipes) tppX++;
    const uint32_t pipesX = divUp(plan.cols, tppX);
    const uint64_t drawStrm = vsc, drawSizes = vsc + uint64_t(kNumVscPipes) * kVscDrawPitch, primStrm = drawSizes + kVscSizesBytes;
    auto crumb = [&](uint32_t v) {
        if (o.gmemBinningTrace && vsc != 0) stream.memWrite(drawSizes + kVscTraceAt, &v, 1);
    };
    crumb(0xa);
    if (vsc != 0) {
        // the binning pass (emit_binning_pass): the whole window, RM6_BIN_VISIBILITY, the bins' layout, every draw once
        regs(stream, REG_A6XX_GRAS_SC_WINDOW_SCISSOR_TL, {regXY(plan.x0, plan.y0), regXY(plan.x0 + plan.cols * plan.binW - 1, plan.y0 + plan.rows * plan.binH - 1)});
        command1(stream, CP_SET_MARKER, setMarker0(RM6_BIN_VISIBILITY));
        command1(stream, CP_SET_VISIBILITY_OVERRIDE, 1);
        command1(stream, CP_SET_MODE, 1);
        stream.waitForIdle();
        reg(stream, REG_A6XX_VFD_MODE_CNTL, A6XX_VFD_MODE_CNTL_RENDER_MODE(BINNING_PASS));
        // (the A7XX's: no LRZ feedback and no FORCE_LRZ_WRITE_DIS in the binning pass, 0x00042a18 for 768 x 672 bins)
        const uint32_t binning = g7 ? binControl(BINNING_PASS, BUFFERS_IN_GMEM, LRZ_FEEDBACK_NONE, plan.binW, plan.binH)
                                    : binControl(BINNING_PASS, BUFFERS_IN_GMEM, o.binControlLrzFeedback ? LRZ_FEEDBACK_EARLY_LRZ_LATE_Z : LRZ_FEEDBACK_NONE,
                                                 plan.binW, plan.binH) | (o.binControlLrzFeedback ? 0u : A6XX_GRAS_BIN_CONTROL_FORCE_LRZ_WRITE_DIS);
        reg(stream, REG_A6XX_GRAS_BIN_CONTROL, binning);
        reg(stream, REG_A6XX_RB_BIN_CONTROL, binning);
        reg(stream, REG_A6XX_RB_BIN_CONTROL2, A6XX_RB_BIN_CONTROL2_BINW(plan.binW) | A6XX_RB_BIN_CONTROL2_BINH(plan.binH));
        // The A7XX's RB_RENDER_CNTL and GRAS_SU_RENDER_CNTL say the binning pass (BINNING, 0x80 in both; update_render_cntl
        // <A7XX> with binning); the draws, which write them 0 in sysmem, leave them to the tiles (encodeDraw)
        if (g7) {
            reg(stream, REG_A6XX_RB_RENDER_CNTL, gen7::kRenderCntlBinning);
            gen7::raw(stream, gen7::REG_A7XX_GRAS_SU_RENDER_CNTL, gen7::kRenderCntlBinning);
        }
        reg(stream, REG_A6XX_VSC_BIN_SIZE, vscBinSize(plan.binW, plan.binH));
        reg64(stream, REG_A6XX_VSC_DRAW_STRM_SIZE_ADDRESS, drawSizes);
        reg(stream, REG_A6XX_VSC_BIN_COUNT, vscBinCount(plan.cols, plan.rows));
        {
            uint32_t pipes[kNumVscPipes] = {};
            uint32_t p = 0;
            for (uint32_t y = 0; y < plan.rows; y += tppY) {
                for (uint32_t x = 0; x < plan.cols; x += tppX) {
                    pipes[p++] = vscPipeConfig(x, y, std::min(tppX, plan.cols - x), std::min(tppY, plan.rows - y));
                }
            }
            stream.registers(REG_A6XX_VSC_PIPE_CONFIG_REG, pipes, kNumVscPipes);
        }
        regs(stream, REG_A6XX_VSC_PRIM_STRM_ADDRESS, {uint32_t(primStrm), uint32_t(primStrm >> 32), kVscPrimPitch, kVscPrimPitch - 64});
        regs(stream, REG_A6XX_VSC_DRAW_STRM_ADDRESS, {uint32_t(drawStrm), uint32_t(drawStrm >> 32), kVscDrawPitch, kVscDrawPitch - 64});
        if (g7) {
            // The A7XX's VSC and CP_SET_BIN_DATA5_OFFSET take the streams' addresses from the command processor's pseudo
            // registers, not from the VSC registers above (turnip's tu_emit_vsc<A7XX>: CP_SET_PSEUDO_REG DRAW_STRM_ADDRESS,
            // DRAW_STRM_SIZE_ADDRESS, PRIM_STRM_ADDRESS). Without them every binned tile read its streams at 0: the phone's
            // first GMEM submission, the SMMU refusing the 3D core at address 0 (run-20261128-020034).
            const uint32_t pseudo[9] = {gen7::kPseudoDrawStrmAddress,     uint32_t(drawStrm),  uint32_t(drawStrm >> 32),
                                        gen7::kPseudoDrawStrmSizeAddress, uint32_t(drawSizes), uint32_t(drawSizes >> 32),
                                        gen7::kPseudoPrimStrmAddress,     uint32_t(primStrm),  uint32_t(primStrm >> 32)};
            stream.packet(gen7::CP_SET_PSEUDO_REG, pseudo, 9);
            // (the A7XX has no PC/VFD_POWER_CNTL to set: tu6_emit_binning_pass writes them on A6XX alone; turnip's tu_emit_vsc
            // ends with VSC_UNKNOWN_0D08 0)
            gen7::raw(stream, gen7::REG_A7XX_VSC_UNKNOWN_0D08, 0);
        } else {
            reg(stream, REG_A6XX_PC_POWER_CNTL, kMagicPcPowerCntl);
            reg(stream, REG_A6XX_VFD_POWER_CNTL, kMagicPcPowerCntl);
        }
        event(stream, UNK_2C);
        reg(stream, REG_A6XX_RB_WINDOW_OFFSET, regXY(0, 0));
        reg(stream, REG_A6XX_SP_TP_WINDOW_OFFSET, regXY(0, 0));
        if (o.gmemGrouped && !o.gmemGroupedNoCtrlReset) reg(stream, REG_A6XX_SP_FS_CTRL_REG0, 0);
        if (o.gmemBinningStage != 1) {
            for (const auto& [at, words] : bodies) stream.indirect(at, words);
        }
        event(stream, UNK_2D);
        // the VSC wrote through the UCHE and the command processor reads the streams uncached: flushed and waited for
        stream.waitForIdle();
        eventTimestamp(stream, CACHE_FLUSH_TS, table + kTableBinFlushAt, kBinFlushValue, false);
        waitForWord(stream, table + kTableBinFlushAt, kBinFlushValue);
        stream.waitForMe();
        crumb(1);
        // A stream past its pipe's limit is cut short and its tiles would miss draws: the command processor compares each
        // used pipe's sizes with the limits (turnip's emit_vsc_overflow_test) and marks the queue's word, which turns the
        // binning off from then on (CommandBuffer::finish) -- this frame is what it is, the next ones draw every draw
        {
            uint32_t used = 0;
            for (uint32_t y = 0; y < plan.rows; y += tppY) used += divUp(plan.cols, tppX);
            const uint64_t flag = drawSizes + kVscOverflowAt;
            for (uint32_t p = 0; p < used; p++) {
                for (uint32_t k = 0; k < 2; k++) {
                    const uint32_t limit = k == 0 ? kVscDrawPitch - 64 : kVscPrimPitch - 64;
                    const uint32_t w[8] = {uint32_t(WRITE_GE) | 1u << 8, (k == 0 ? 0x0c78u : 0x0c58u) + p, 0, limit, ~0u, uint32_t(flag), uint32_t(flag >> 32), 1u + k};
                    stream.packet(CP_COND_WRITE5, w, 8);
                }
            }
            stream.packet(CP_WAIT_MEM_WRITES, nullptr, 0);
        }
        // (and what the VSC says it wrote: VSC_STATE, VSC_PRIM_STRM_SIZE and VSC_DRAW_STRM_SIZE, 32 pipes each, after the word)
        for (uint32_t k = 0; o.gmemBinningTrace && k < 3; k++) {
            const uint64_t at = drawSizes + kVscTraceAt + 0x80 * (k + 1);
            const uint32_t w[3] = {(0x0c38u + 0x20u * k) | 32u << CP_REG_TO_MEM_0_CNT__SHIFT, uint32_t(at), uint32_t(at >> 32)};
            stream.packet(CP_REG_TO_MEM, w, 3);
        }
    }
    // (the tiles render: RB_RENDER_CNTL TYPE_TILED, 0, and GRAS_SU_RENDER_CNTL 0, as freedreno's tiles have them)
    if (g7) {
        reg(stream, REG_A6XX_RB_RENDER_CNTL, 0);
        gen7::raw(stream, gen7::REG_A7XX_GRAS_SU_RENDER_CNTL, 0);
    }
    for (uint32_t ry = 0; ry < plan.rows; ry++) {
        for (uint32_t rx = 0; rx < plan.cols; rx++) {
            const bool reverse = o.gmemBinningStage == 8;   // (the bisect's: the tiles last to first)
            const uint32_t ty = reverse ? plan.rows - 1 - ry : ry, tx = reverse ? plan.cols - 1 - rx : rx;
            const uint32_t x1 = plan.x0 + tx * plan.binW, y1 = plan.y0 + ty * plan.binH;
            const uint32_t x2 = x1 + plan.binW - 1, y2 = y1 + plan.binH - 1;
            // tu6_emit_tile_select without a binning pass: every draw visits every tile, the window scissor keeping
            // what it writes inside this one; the window offset makes the tile's corner GMEM's origin. The window is
            // the whole bin even past the target's edge, as turnip's is: the draws' own scissors stop at the edge, and
            // the event blit's granules there are in the bin
            command1(stream, CP_SET_MARKER, setMarker0(RM6_BIN_RENDER_START) | A6XX_CP_SET_MARKER_0_USES_GMEM);
            reg(stream, REG_A6XX_GRAS_BIN_CONTROL, bin);
            reg(stream, REG_A6XX_RB_BIN_CONTROL, bin);
            reg(stream, REG_A6XX_RB_BIN_CONTROL2, A6XX_RB_BIN_CONTROL2_BINW(plan.binW) | A6XX_RB_BIN_CONTROL2_BINH(plan.binH));
            reg(stream, REG_A6XX_VFD_MODE_CNTL, A6XX_VFD_MODE_CNTL_RENDER_MODE(RENDERING_PASS));
            regs(stream, REG_A6XX_GRAS_SC_WINDOW_SCISSOR_TL, {regXY(x1, y1), regXY(x2, y2)});
            regs(stream, REG_A6XX_GRAS_2D_RESOLVE_CNTL_1, {regXY(x1, y1), regXY(x2, y2)});
            reg(stream, REG_A6XX_RB_WINDOW_OFFSET, regXY(x1, y1));
            reg(stream, REG_A6XX_RB_WINDOW_OFFSET2, regXY(x1, y1));
            reg(stream, REG_A6XX_SP_WINDOW_OFFSET, regXY(x1, y1));
            reg(stream, REG_A6XX_SP_TP_WINDOW_OFFSET, regXY(x1, y1));
            const bool streams = vsc != 0 && (o.gmemBinningStage == 0 || o.gmemBinningStage >= 3);
            // Turnip's conditional loads and stores (tu_render_pass_cond_config): where the binning pass found no
            // primitive the tile is left as memory has it -- no load, no store. Not an attachment's the tiles clear
            // (a Clear is no primitive: its tiles must be stored), nor a resolve (stored whatever the draws).
            const bool conditional = streams && o.gmemBinningStage == 0 && o.gmemCondLoadStore;
            if (streams) {
                // this tile's streams: its pipe's, and its place in the pipe (fd6_emit_tile_prep)
                const uint32_t pipe = (ty / tppY) * pipesX + tx / tppX;
                const uint32_t px = (tx / tppX) * tppX, py = (ty / tppY) * tppY;
                const uint32_t pw = std::min(tppX, plan.cols - px), ph = std::min(tppY, plan.rows - py);
                const uint32_t n = (ty - py) * pw + (tx - px);
                crumb(0x100 + ty * plan.cols + tx);
                stream.waitForMe();
                command1(stream, CP_SET_MODE, 0);
                // (by offsets from the VSC registers the binning pass set, as turnip on A6XX; fd6's CP_SET_BIN_DATA5 with the
                // addresses works as well, stage 7, once RM6_BIN_END_OF_DRAWS lets each tile's streams go)
                const uint32_t w[4] = {cpSetBinData5_0(pw * ph, n), pipe * kVscDrawPitch, pipe * 4, pipe * kVscPrimPitch};
                if (o.gmemBinningStage == 7) {
                    const uint64_t d = drawStrm + uint64_t(pipe) * kVscDrawPitch, z = drawSizes + pipe * 4ull, q = primStrm + uint64_t(pipe) * kVscPrimPitch;
                    const uint32_t a[7] = {w[0], uint32_t(d), uint32_t(d >> 32), uint32_t(z), uint32_t(z >> 32), uint32_t(q), uint32_t(q >> 32)};
                    stream.packet(CP_SET_BIN_DATA5, a, 7);
                } else if (o.gmemBinningStage != 6) {
                    stream.packet(CP_SET_BIN_DATA5_OFFSET, w, 4);
                }
                // the tile's bit of what the binning pass left in its pipe's VSC_STATE, as the predicate of the
                // conditional loads and stores below (tu6_emit_tile_select's tu6_emit_cond_for_load_stores, after the
                // CP_WAIT_FOR_ME above)
                if (conditional) command1(stream, CP_REG_TEST, cpRegTest0(REG_A6XX_VSC_STATE_REG(pipe), n, true));
                command1(stream, CP_SET_VISIBILITY_OVERRIDE, o.gmemBinningStage == 5 ? 1 : 0);
                if (o.gmemBinningStage != 4) command1(stream, CP_SKIP_IB2_ENABLE_GLOBAL, 1);   // (fd6_emit_tile_prep's, with a binning pass)
                crumb(0x200 + ty * plan.cols + tx);
            } else {
                command1(stream, CP_SET_VISIBILITY_OVERRIDE, 1);
                command1(stream, CP_SET_MODE, 0);
            }
            // (the bins' samples again: a draw's MSAA state sets RB_BLIT_GMEM_MSAA_CNTL to 0, and the last tile's draws ran)
            if (plan.samples > 1) reg(stream, REG_A6XX_RB_BLIT_GMEM_MSAA_CNTL, A6XX_RB_BLIT_GMEM_MSAA_CNTL_SAMPLES(gmemSamples));
            for (uint32_t i = 0; o.gmemLoad && i < kMaxColorOutputs; i++) {
                if (!((load >> i) & 1)) continue;
                if (conditional && !((clear >> i) & 1)) {
                    pm4::Stream body;
                    blitInto(body, i, BLIT_EVENT_LOAD);
                    condExec(stream, body);
                } else {
                    blit(i, BLIT_EVENT_LOAD);
                }
            }
            // a Clear in the tile (clear_gmem_attachment): the base format, the colour, all four components
            for (uint32_t i = 0; clearWords != nullptr && i < kMaxColorOutputs; i++) {
                if (!((clear >> i) & 1)) continue;
                reg(stream, REG_A6XX_RB_BLIT_DST_INFO, rbBlitDstInfo(colorFmt(attachmentOf(pass, i).texture->info()), TILE6_LINEAR, WZYX));
                reg(stream, REG_A6XX_RB_BLIT_INFO, rbBlitInfo(BLIT_EVENT_CLEAR, false, 0xf));
                reg(stream, REG_A6XX_RB_BLIT_BASE_GMEM, plan.base[i]);
                reg(stream, REG_A6XX_RB_UNKNOWN_88D0, 0);
                regs(stream, REG_A6XX_RB_BLIT_CLEAR_COLOR_DW0, {clearWords[i][0], clearWords[i][1], clearWords[i][2], clearWords[i][3]});
                event(stream, BLIT);
            }
            // ...and the depth's and the stencil's in their bins (tu_emit_clear_gmem_attachment's D32_SFLOAT_S8_UINT: the
            // depth as Z32_FLOAT, its float's bits; the stencil plane as S8_UINT, its value; every sample of the bin)
            for (uint32_t zs = 0; zs < 2; zs++) {
                if (!((clear >> (zs == 0 ? kGmemClearDepthBit : kGmemClearStencilBit)) & 1)) continue;
                const float depth = float(pass.clearDepth);
                uint32_t value = pass.clearStencil & 0xff;
                if (zs == 0) memcpy(&value, &depth, 4);
                reg(stream, REG_A6XX_RB_BLIT_DST_INFO, rbBlitDstInfo(zs == 0 ? FMT6_32_FLOAT : FMT6_8_UINT, TILE6_LINEAR, WZYX));
                reg(stream, REG_A6XX_RB_BLIT_INFO, rbBlitInfo(BLIT_EVENT_CLEAR, false, 0xf));
                reg(stream, REG_A6XX_RB_BLIT_BASE_GMEM, zs == 0 ? plan.depthBase : plan.stencilBase);
                reg(stream, REG_A6XX_RB_UNKNOWN_88D0, 0);
                regs(stream, REG_A6XX_RB_BLIT_CLEAR_COLOR_DW0, {value, 0, 0, 0});
                event(stream, BLIT);
            }
            // A framebuffer fetch reads GMEM through the texture caches, which still hold what the last tile's fetches
            // read at the same GMEM addresses (probe "GMEM: framebuffer fetch": 9221 pixels of 24 tiles from the tile
            // before): dropped once a tile, the loads waited for first
            // (and, under gmemCondDraws, both the invalidation and the draws behind the tile's bit: where no primitive
            // reaches the tile nothing of the draws can, and a fetch has nothing to read -- the CC's glass passes, a few
            // draws over 56 tiles of which most stay empty, each ran its draws' words and dropped the texture caches)
            pm4::Stream drawn;
            pm4::Stream& into = conditional && o.gmemCondDraws ? drawn : stream;
            if (fetch) {
                // On the A7XX the tile's loads and clears reach GMEM through the colour CCU, and the texture unit reads
                // GMEM behind it: until PC_CCU_FLUSH_COLOR_TS has completed, a fetch reads what GMEM held before. The
                // first tile showed it (probe gmem_fetch_map: the last 96 of 608 rows garbage; RB_DONE_TS, CACHE_FLUSH_TS,
                // CP_WAIT_FOR_ME and an earlier CACHE_INVALIDATE changed nothing), the later ones having had their CCU
                // flushed by the tile before's store blits: Control Center's dark box behind the rotation-lock glyph and
                // the music card's striped edge. Each fetching tile with a load or a clear waits for it, the timestamp a
                // value of its own a tile in the slot the tail's blit flush overwrites at the end.
                const bool blitted = (o.gmemLoad && load != 0) || (clearWords != nullptr && clear != 0);
                if (g7 && blitted && o.gmemFetchCcuFlush) {
                    const uint32_t v = 0x100u + ty * plan.cols + tx;
                    eventTimestamp(into, PC_CCU_FLUSH_COLOR_TS, table + kTableBlitFlushAt, v, false);
                    waitForWord(into, table + kTableBlitFlushAt, v);
                }
                into.waitForIdle();
                event(into, CACHE_INVALIDATE);
            }
            if (o.gmemGrouped && !o.gmemGroupedNoCtrlReset) reg(stream, REG_A6XX_SP_FS_CTRL_REG0, 0);
            // (an IB2: the draws' words once in memory, not once a tile in the stream; IB2s, past what one IB_SIZE counts)
            for (const auto& [at, words] : bodies) into.indirect(at, words);
            if (&into == &drawn) condExec(stream, drawn);
            crumb(0x300 + ty * plan.cols + tx);
            // The command processor queues each tile's streams and lets one go only at this marker (tu6_render_tile's,
            // under hw binning): without it the third tile's CP_SET_BIN_DATA5 found the queue full and its draws hung
            // in PC, in whichever order the tiles ran (probe --bin-trace)
            if (streams && o.gmemBinningStage != 9) command1(stream, CP_SET_MARKER, setMarker0(RM6_BIN_END_OF_DRAWS) | A6XX_CP_SET_MARKER_0_USES_GMEM);
            command1(stream, CP_SKIP_IB2_ENABLE_GLOBAL, 0);
            command1(stream, CP_SET_MARKER, setMarker0(RM6_BIN_RESOLVE) | A6XX_CP_SET_MARKER_0_USES_GMEM);
            if (plan.samples > 1) reg(stream, REG_A6XX_RB_BLIT_GMEM_MSAA_CNTL, A6XX_RB_BLIT_GMEM_MSAA_CNTL_SAMPLES(gmemSamples));
            for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
                if (((store >> i) & 1) && conditional && !((clear >> i) & 1)) {
                    pm4::Stream body;
                    blitInto(body, i, BLIT_EVENT_STORE);
                    condExec(stream, body);
                } else if ((store >> i) & 1) {
                    blit(i, BLIT_EVENT_STORE);
                }
                // (the resolve: the bin's samples averaged into the resolveTexture -- tu_store_gmem_attachment's fast path,
                // a store whose destination has fewer samples than GMEM)
                if ((resolve >> i) & 1) blit(i, BLIT_EVENT_STORE, true);
            }
            if (o.gmemTileWfi) stream.waitForIdle();
            command1(stream, CP_SET_MARKER, setMarker0(RM6_BIN_RENDER_END));
            crumb(0x400 + ty * plan.cols + tx);
        }
    }
    // (the draw-state groups put away: a draw after this pass, in sysmem, would otherwise have the last of them run before it)
    if (o.gmemGrouped) {
        const uint32_t off[3] = {setDrawState0(0, CP_SET_DRAW_STATE__0_DISABLE_ALL_GROUPS, 0), 0, 0};
        stream.packet(CP_SET_DRAW_STATE, off, 3);
    }
    // the stores out of the blit cache (tu6_tile_render_end's FD_CCU_CLEAN_BLIT_CACHE: PC_CCU_RESOLVE_TS on A6XX), waited
    // for as the tail waits for its flushes; then the CCU back where every other pass here expects it
    if (cheapBreak && g7) {
        event(stream, PC_CCU_RESOLVE_TS);
    } else {
        eventTimestamp(stream, PC_CCU_RESOLVE_TS, table + kTableBlitFlushAt, kBlitFlushValue, false);
        waitForWord(stream, table + kTableBlitFlushAt, kBlitFlushValue);
        stream.waitForIdle();
    }
    if (g7) {
        // (GMEM to sysmem: the CCU's lines dropped, nothing to clean -- tu_emit_cache_flush_ccu -- then the sysmem split
        // batchStart writes and the sysmem pass's A7XX registers back for the tail and what follows)
        event(stream, PC_CCU_INVALIDATE_COLOR);
        event(stream, PC_CCU_INVALIDATE_DEPTH);
        gen7::raw(stream, gen7::REG_A7XX_RB_CCU_CNTL2, gen7::rbCcuCntl2(kChipA730, false));
        gen7::tileRegisters(stream, false);
    } else {
        reg(stream, REG_A6XX_RB_CCU_CNTL, rbCcuCntlSysmem() | (o.ccuConcurrentResolve ? A6XX_RB_CCU_CNTL_CONCURRENT_RESOLVE : 0u));
    }
    crumb(0x999);
}

bool encodeClear(pm4::Stream& stream, const RenderPass& pass, uint64_t table, uint8_t* tableCpu, std::string* why, const Options& o, bool cheapBreak) {
    if (stream.gen7() && o.tailTimestampBit)
        return refuse(why, "the A730's events complete by an explicit value (CP_EVENT_WRITE7), not the A6XX's timestamp bit");
    if (!checkTarget(pass, why)) {
        return false;
    }
    const bool depthClear = (pass.depth != nullptr && pass.depthLoad == LoadAction::kClear) || (pass.stencil != nullptr && pass.stencilLoad == LoadAction::kClear);
    if (!anyColorClear(pass) && !depthClear) {
        return refuse(why, "a pass without a draw and with load action " + n(uint32_t(pass.load)) + ": only a Clear writes anything then");
    }
    ClearWords clears[kMaxColorOutputs];
    if (!clearsOf(pass, clears, why)) {
        return false;
    }
    tableStart(tableCpu);
    passStart(stream, windowOf(pass).first, windowOf(pass).second, table, o);
    clearAll(stream, pass, clears, table);
    zsClears(stream, pass, table);
    if (!cheapBreak) passTail(stream, table, o, pass.depth != nullptr);
    return true;
}

uint32_t halfBitsOf(float f) { return halfOf(f); }

bool encodeBlit(pm4::Stream& stream, const Texture& src, uint32_t srcLevel, BlitRect s, const Texture& dst, uint32_t dstLevel, BlitRect d, bool linear,
                uint64_t table, uint8_t* tableCpu, std::string* why, const Options& o, bool cheapBreak) {
    const FormatInfo &sf = src.info(), &df = dst.info();
    if (sf.depth || df.depth) {
        return refuse(why, std::string("a copy of a ") + (sf.depth ? sf.name : df.name) + " texture: a depth texture is tiled, the 2D copy is written for linear ones");
    }
    // A compressed texture on either side (UBWC, read and written by the 2D engine through its flag buffer as turnip's
    // r2d_src and r2d_dst do over a UBWC view): a copy of its own format, pixel for pixel, of its one level -- or a
    // multisample attachment's resolve into one, which turnip's resolve_sysmem sends through the same r2d_dst. A scale, a
    // filter or a turn into or out of one is nothing anything here asks for, and is refused rather than sent unmeasured
    if ((src.compressed() || dst.compressed()) &&
        (sf.fmt6 != df.fmt6 || sf.swap != df.swap || srcLevel != 0 || dstLevel != 0 || linear || o.rotate2d != 0 || s.w != d.w || s.h != d.h)) {
        return refuse(why, std::string("a copy ") + (src.compressed() ? "from" : "into") + " a compressed texture: of its own format, pixel for pixel, unturned, " +
                               "from and into level 0 is what is served");
    }
    if (sf.fmt6 != df.fmt6 || sf.swap != df.swap) {
        return refuse(why, std::string("a copy from ") + sf.name + " to " + df.name + ": the two must be one pixel format (an sRGB pair is one)");
    }
    if (srcLevel >= src.levels() || dstLevel >= dst.levels()) {
        return refuse(why, "a copy from mip level " + n(srcLevel) + " of " + n(src.levels()) + " into level " + n(dstLevel) + " of " + n(dst.levels()));
    }
    const TextureLevel SL = src.level(srcLevel), DL = dst.level(dstLevel);
    auto inside = [](const BlitRect& r, const TextureLevel& l) { return r.w != 0 && r.h != 0 && uint64_t(r.x) + r.w <= l.width && uint64_t(r.y) + r.h <= l.height; };
    if (!inside(s, SL) || !inside(d, DL)) {
        return refuse(why, "a copy of " + n(s.w) + " x " + n(s.h) + " at (" + n(s.x) + ", " + n(s.y) + ") of a " + n(SL.width) + " x " + n(SL.height) + " level into " +
                               n(d.w) + " x " + n(d.h) + " at (" + n(d.x) + ", " + n(d.y) + ") of a " + n(DL.width) + " x " + n(DL.height) + " one: a rectangle outside its level or empty");
    }
    // a quarter turn (ROTATE_90, ROTATE_270) lays a W x H rectangle down as H x W: that is the copy's own size, not a
    // scale, and the engine is asked for nothing it has not been measured doing (the probe's rotations), so it is copied
    // pixel for pixel or refused
    if (o.rotate2d > 5) {
        return refuse(why, "a copy turned by rotation " + n(o.rotate2d) + ": a6xx_rotation has 0 to 5");
    }
    const bool quarter = o.rotate2d == 1 || o.rotate2d == 3;
    const bool scaled = quarter ? (s.w != d.h || s.h != d.w) : (s.w != d.w || s.h != d.h);
    if (o.rotate2d != 0 && (scaled || linear || src.samples() != 1)) {
        return refuse(why, "a turned copy that scales, filters or resolves: " + n(s.w) + " x " + n(s.h) + " into " + n(d.w) + " x " + n(d.h) +
                               " by rotation " + n(o.rotate2d) + " is copied pixel for pixel or not at all");
    }
    // A multisample source is a resolve (turnip's resolve_sysmem through r2d): the engine reads its SAMPLES samples a
    // pixel and, for a float or unorm format, averages them (fdl6_view_init's samples_average); an integer one takes
    // sample 0, as Metal's resolve of an integer attachment does. Nothing is written into a multisample texture here.
    if (dst.samples() != 1) {
        return refuse(why, "a copy into a multisample texture: its samples are drawn, cleared or resolved from, not copied into");
    }
    if (src.samples() != 1 && (scaled || linear)) {
        return refuse(why, "a resolve that scales or filters: a multisample source is resolved pixel for pixel");
    }
    if (linear && scaled && sf.element != kElemFloat) {
        return refuse(why, std::string("a linear scale of ") + sf.name + ": an integer format is not filtered");
    }
    if (&src == &dst && srcLevel == dstLevel && s.x < d.x + d.w && d.x < s.x + s.w && s.y < d.y + d.h && d.y < s.y + s.h) {
        return refuse(why, "a copy within one level whose two rectangles overlap: the engine reads and writes the same memory in no order");
    }
    // The formats the engine is given: the texture's own, or -- for a copy of a format whose intermediate is not worked
    // out below, pixel for pixel and unscaled -- a format of the same size that moves the bits as they are: 8-bit unorm
    // for 1, 2 and 4 bytes (a unorm8 copy is exact), 32-bit uint pairs and quads for 8 and 16. RGBA8Snorm and
    // RGBA16Unorm, which Resident Evil 4 uploads, go that way; nothing about them is converted, so nothing can be wrong.
    a6xx_format srcFmt = sf.fmt6, dstFmt = colorFmt(df);
    a3xx_color_swap srcSwap = sf.swap, dstSwap = df.swap;
    bool dstInt = df.element == kElemInt, dstUint = df.element == kElemUint;
    uint32_t ifmt;
    switch (df.fmt6) {
    case FMT6_A8_UNORM: case FMT6_8_UNORM: case FMT6_8_8_UNORM: case FMT6_8_8_8_8_UNORM: case FMT6_5_6_5_UNORM: case FMT6_5_5_5_1_UNORM:
        ifmt = R2D_UNORM8;
        break;
    case FMT6_16_FLOAT: case FMT6_16_16_FLOAT: case FMT6_16_16_16_16_FLOAT: case FMT6_11_11_10_FLOAT: case FMT6_10_10_10_2_UNORM: ifmt = R2D_FLOAT16; break;
    case FMT6_32_FLOAT: case FMT6_32_32_FLOAT: case FMT6_32_32_32_32_FLOAT: ifmt = R2D_FLOAT32; break;
    case FMT6_32_UINT: case FMT6_32_32_32_32_UINT: ifmt = R2D_INT32; break;
    default: {
        const uint32_t bpp = df.bytesPerPixel;
        if (scaled || linear || src.samples() != 1 || sf.bytesPerPixel != bpp || df.blockW != 1 || sf.blockW != 1 ||
            (bpp != 1 && bpp != 2 && bpp != 4 && bpp != 8 && bpp != 16)) {
            return refuse(why, std::string("a copy of ") + df.name + ": the 2D engine's intermediate format for it is not worked out here, and the copy " +
                                   "is not one of the same size pixel for pixel that could move the bits as they are");
        }
        srcFmt = dstFmt = bpp == 1 ? FMT6_8_UNORM : bpp == 2 ? FMT6_8_8_UNORM : bpp == 4 ? FMT6_8_8_8_8_UNORM : bpp == 8 ? FMT6_32_32_UINT : FMT6_32_32_32_32_UINT;
        srcSwap = dstSwap = WZYX;
        dstInt = false;
        dstUint = bpp >= 8;
        ifmt = bpp >= 8 ? R2D_INT32 : R2D_UNORM8;
        break;
    }
    }
    // an sRGB format filtered in linear space reads and writes through the sRGB conversion (and the UNORM8_SRGB
    // intermediate, r2d_setup_common); a copy, scaled or not, otherwise moves the stored bytes as they are
    const bool srgb = linear && scaled && sf.srgb;
    if (srgb) ifmt = R2D_UNORM8_SRGB;
    tableStart(tableCpu);
    passStart(stream, DL.width, DL.height, table, o);
    const uint32_t blit = rb2dBlitCntlCopy(dstFmt, ifmt) | (o.rotate2d & A6XX_RB_2D_BLIT_CNTL_ROTATE__MASK);
    reg(stream, REG_A6XX_RB_2D_UNKNOWN_8C01, 0);
    reg(stream, REG_A6XX_RB_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_GRAS_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_SP_2D_DST_FORMAT, sp2dDstFormat(dstFmt, dstInt, dstUint, srgb));
    // the source rectangle then the destination one: six consecutive registers (BR inclusive in both)
    regs(stream, REG_A6XX_GRAS_2D_SRC_TL_X, {gras2dSrc(s.x), gras2dSrc(s.x + s.w - 1), gras2dSrc(s.y), gras2dSrc(s.y + s.h - 1), regXY(d.x, d.y),
                                            regXY(d.x + d.w - 1, d.y + d.h - 1)});
    const uint64_t from = src.levelAddress(srcLevel), to = dst.levelAddress(dstLevel);
    const a3xx_msaa_samples srcSamples = src.samples() == 4 ? MSAA_FOUR : src.samples() == 2 ? MSAA_TWO : MSAA_ONE;
    const uint32_t srcInfo = sp2dSrcInfo(srcFmt, srcSwap, srgb, linear && scaled) | A6XX_SP_PS_2D_SRC_INFO_SAMPLES(srcSamples) |
                             (srcSamples != MSAA_ONE && sf.element == kElemFloat ? A6XX_SP_PS_2D_SRC_INFO_SAMPLES_AVERAGE : 0u);
    if (src.compressed()) {
        // out of a UBWC layout (r2d_src over a UBWC view, tu_clear_blit.cc:268-301; fdl6_view_init's SP_PS_2D_SRC_INFO,
        // fd6_view.c:320-332): TILE6_3, WZYX (the layout's order; the destination's swap puts a BGRA texture's back),
        // FLAGS, and the flag buffer in SP_PS_2D_SRC_FLAGS
        const uint32_t tiled = (srcInfo & ~(A6XX_SP_PS_2D_SRC_INFO_TILE_MODE__MASK | A6XX_SP_PS_2D_SRC_INFO_COLOR_SWAP__MASK)) |
                               field(TILE6_3, A6XX_SP_PS_2D_SRC_INFO_TILE_MODE__SHIFT, A6XX_SP_PS_2D_SRC_INFO_TILE_MODE__MASK) |
                               field(WZYX, A6XX_SP_PS_2D_SRC_INFO_COLOR_SWAP__SHIFT, A6XX_SP_PS_2D_SRC_INFO_COLOR_SWAP__MASK) | A6XX_SP_PS_2D_SRC_INFO_FLAGS;
        regs(stream, REG_A6XX_SP_PS_2D_SRC_INFO, {tiled, sp2dSrcSize(SL.width, SL.height), uint32_t(from), uint32_t(from >> 32), sp2dSrcPitch(uint32_t(SL.pitch))});
        regs(stream, REG_A6XX_SP_PS_2D_SRC_FLAGS, {uint32_t(src.flagAddress()), uint32_t(src.flagAddress() >> 32), A6XX_SP_PS_2D_SRC_FLAGS_PITCH(src.flagPitch())});
    } else {
        regs(stream, REG_A6XX_SP_PS_2D_SRC_INFO, {srcInfo, sp2dSrcSize(SL.width, SL.height), uint32_t(from),
                                                  uint32_t(from >> 32), sp2dSrcPitch(uint32_t(SL.pitch))});
        regs(stream, REG_A6XX_SP_PS_2D_SRC_FLAGS, {0, 0, 0});
    }
    if (dst.compressed()) {
        // into a UBWC layout (r2d_dst over a UBWC view, tu_clear_blit.cc; fdl6_view_init's RB_2D_DST_INFO): TILE6_3, WZYX
        // (the layout's order, the source's swap reordering a BGRA texture's bytes into it), FLAGS, and its flag buffer
        regs(stream, REG_A6XX_RB_2D_DST_INFO, {rb2dDstInfo(dstFmt, TILE6_3, WZYX, srgb) | A6XX_RB_2D_DST_INFO_FLAGS, uint32_t(to), uint32_t(to >> 32),
                                                A6XX_RB_2D_DST_PITCH(uint32_t(DL.pitch))});
        regs(stream, REG_A6XX_RB_2D_DST_FLAGS, {uint32_t(dst.flagAddress()), uint32_t(dst.flagAddress() >> 32), A6XX_RB_2D_DST_FLAGS_PITCH(dst.flagPitch())});
    } else {
        regs(stream, REG_A6XX_RB_2D_DST_INFO, {rb2dDstInfo(dstFmt, TILE6_LINEAR, dstSwap, srgb), uint32_t(to), uint32_t(to >> 32), A6XX_RB_2D_DST_PITCH(uint32_t(DL.pitch))});
        regs(stream, REG_A6XX_RB_2D_DST_FLAGS, {0, 0, 0});
    }
    command1(stream, CP_BLIT, cpBlit0(BLIT_OP_SCALE));
    // what a Clear's fill does after it, and then the pass's tail: the copy is in memory when the next thing reads it
    if (cheapBreak && stream.gen7()) {
        event(stream, PC_CCU_FLUSH_COLOR_TS);
        event(stream, PC_CCU_INVALIDATE_COLOR);
        stream.waitForIdle();
    } else {
        eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, table + kTableClearFlushAt, kClearFlushValue, false);
        waitForWord(stream, table + kTableClearFlushAt, kClearFlushValue);
        event(stream, PC_CCU_INVALIDATE_COLOR);
        stream.waitForIdle();
        if (!cheapBreak) passTail(stream, table, o, false);
    }
    return true;
}

void encodeBytes(pm4::Stream& stream, uint64_t from, uint64_t to, uint64_t length, uint64_t table, uint8_t* tableCpu, const Options& o, bool cheapBreak) {
    constexpr uint32_t kRow = 0x4000;   // the widest row: GRAS_2D_*'s 14-bit x, and the size turnip keeps x + width under
    tableStart(tableCpu);
    passStart(stream, kRow, 1, table, o);
    const uint32_t blit = rb2dBlitCntlCopy(FMT6_8_UNORM, R2D_UNORM8);
    reg(stream, REG_A6XX_RB_2D_UNKNOWN_8C01, 0);
    reg(stream, REG_A6XX_RB_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_GRAS_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_SP_2D_DST_FORMAT, sp2dDstFormat(FMT6_8_UNORM, false, false, false));
    while (length != 0) {
        const uint32_t sx = uint32_t(from & 63), dx = uint32_t(to & 63);
        const uint32_t w = uint32_t(std::min<uint64_t>(length, kRow - std::max(sx, dx)));
        const uint64_t sbase = from & ~uint64_t(63), dbase = to & ~uint64_t(63);
        // one row each, its pitch the row rounded up to 64 bytes (a row of one is never stepped past, but the pitch
        // still says how wide a row is)
        const uint32_t spitch = (sx + w + 63) & ~63u, dpitch = (dx + w + 63) & ~63u;
        regs(stream, REG_A6XX_GRAS_2D_SRC_TL_X, {gras2dSrc(sx), gras2dSrc(sx + w - 1), gras2dSrc(0), gras2dSrc(0), regXY(dx, 0), regXY(dx + w - 1, 0)});
        regs(stream, REG_A6XX_SP_PS_2D_SRC_INFO, {sp2dSrcInfo(FMT6_8_UNORM, WZYX, false, false), sp2dSrcSize(sx + w, 1), uint32_t(sbase),
                                                  uint32_t(sbase >> 32), sp2dSrcPitch(spitch)});
        regs(stream, REG_A6XX_SP_PS_2D_SRC_FLAGS, {0, 0, 0});
        regs(stream, REG_A6XX_RB_2D_DST_INFO, {rb2dDstInfo(FMT6_8_UNORM, TILE6_LINEAR, WZYX, false), uint32_t(dbase), uint32_t(dbase >> 32), A6XX_RB_2D_DST_PITCH(dpitch)});
        regs(stream, REG_A6XX_RB_2D_DST_FLAGS, {0, 0, 0});
        command1(stream, CP_BLIT, cpBlit0(BLIT_OP_SCALE));
        from += w;
        to += w;
        length -= w;
    }
    if (cheapBreak && stream.gen7()) {
        event(stream, PC_CCU_FLUSH_COLOR_TS);
        event(stream, PC_CCU_INVALIDATE_COLOR);
        stream.waitForIdle();
    } else {
        eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, table + kTableClearFlushAt, kClearFlushValue, false);
        waitForWord(stream, table + kTableClearFlushAt, kClearFlushValue);
        event(stream, PC_CCU_INVALIDATE_COLOR);
        stream.waitForIdle();
        if (!cheapBreak) passTail(stream, table, o, false);
    }
}

}  // namespace render

namespace {
// What of a draw's words is its program, as Gallium's program state object and turnip's PROGRAM_CONFIG and shader draw
// states have it: HLSQ_INVALIDATE_CMD, the stages' SP_xS_CONFIG / HLSQ_xS_CNTL, each stage's CTRL_REG0, INSTRLEN, the
// OBJ_START block and HW_STACK_OFFSET, and the preloads of its code (ST6_SHADER into SB6_VS_SHADER / SB6_FS_SHADER).
// Both witnesses invalidate and preload only when the program changes, and load the constants, textures and samplers of
// every draw without an invalidate; this driver did both for every draw -- in a pass in tiles, in every tile again:
// Maps' 106 draws in 112 tiles preloaded their code some 12 000 times a frame.
bool programRegister(uint32_t reg) {
    using namespace a6xx;
    switch (reg) {
    case REG_A6XX_HLSQ_INVALIDATE_CMD:
    case REG_A6XX_SP_VS_CONFIG: case REG_A6XX_HLSQ_VS_CNTL: case REG_A6XX_SP_HS_CONFIG: case REG_A6XX_HLSQ_HS_CNTL:
    case REG_A6XX_SP_DS_CONFIG: case REG_A6XX_HLSQ_DS_CNTL: case REG_A6XX_SP_GS_CONFIG: case REG_A6XX_HLSQ_GS_CNTL:
    case REG_A6XX_SP_FS_CONFIG: case REG_A6XX_HLSQ_FS_CNTL:
    case REG_A6XX_SP_VS_CTRL_REG0: case REG_A6XX_SP_VS_INSTRLEN: case REG_A6XX_SP_VS_PVT_MEM_HW_STACK_OFFSET:
    case REG_A6XX_SP_FS_CTRL_REG0: case REG_A6XX_SP_FS_INSTRLEN: case REG_A6XX_SP_FS_PVT_MEM_HW_STACK_OFFSET:
        return true;
    default:
        return (reg >= REG_A6XX_SP_VS_OBJ_FIRST_EXEC_OFFSET && reg < REG_A6XX_SP_VS_OBJ_FIRST_EXEC_OFFSET + 7) ||
               (reg >= REG_A6XX_SP_FS_OBJ_FIRST_EXEC_OFFSET && reg < REG_A6XX_SP_FS_OBJ_FIRST_EXEC_OFFSET + 7);
    }
}
// ...and a load of a stage's code (W: the packet's first word)
bool programLoad(uint32_t opcode, uint32_t w) {
    using namespace a6xx;
    if (opcode != CP_LOAD_STATE6 && opcode != CP_LOAD_STATE6_GEOM && opcode != CP_LOAD_STATE6_FRAG) return false;
    const uint32_t type = (w & CP_LOAD_STATE6_0_STATE_TYPE__MASK) >> CP_LOAD_STATE6_0_STATE_TYPE__SHIFT;
    const uint32_t block = (w & CP_LOAD_STATE6_0_STATE_BLOCK__MASK) >> CP_LOAD_STATE6_0_STATE_BLOCK__SHIFT;
    return type == ST6_SHADER && (block == SB6_VS_SHADER || block == SB6_FS_SHADER);
}
// the program part of a draw's words, in order (each register write as reg, value; each load as its words)
void programPart(const std::vector<uint32_t>& w, std::vector<uint32_t>* out) {
    out->clear();
    for (size_t i = 0; i < w.size();) {
        const pm4::Header h = render::ownHeader(w[i]);
        if (h.kind == pm4::Header::kRegisters) {
            for (uint32_t k = 0; k < h.count; k++) {
                if (programRegister(h.reg + k)) out->push_back(h.reg + k), out->push_back(w[i + 1 + k]);
            }
        } else if (h.count != 0 && programLoad(h.opcode, w[i + 1])) {
            out->insert(out->end(), w.begin() + ptrdiff_t(i), w.begin() + ptrdiff_t(i + 1 + h.count));
        }
        i += 1 + h.count;
    }
}
}  // namespace

// a pass's words onto the command buffer's stream behind a NOP that marks where an encoder began (for whoever reads
// the stream back). Copied as they are: FROM is whole packets made by Stream, each header already what registers() or
// packet() would write again -- taken apart and written again packet by packet, a draw's 588 words were 6% of the
// window server's render thread on the A730, which keeps every draw's state (no deduplication there).
void appendStream(pm4::Stream& to, const pm4::Stream& from) {
    to.packet(pm4::kNop, nullptr, 0);
    to.append(from);
}

// appendStream for the draws of one pass, leaving out every register write that puts the value the register already
// holds from earlier in the pass (REGS, as written so far). A draw re-emits all of its state -- 519 of a lone draw's 588
// words are register writes -- and CoreAnimation's draws in one pass differ in a handful, while the command processor's
// time for a draw (12.4 us measured, probe "pass cost") goes on reading them. Written whatever it holds: a register
// that is a command (HLSQ_INVALIDATE_CMD). Forgotten: everything, at a packet that may change registers behind the
// stream's back -- anything but the waits, loads, draws, events and markers a draw is made of.
bool appendDeduped(pm4::Stream& to, const pm4::Stream& from, CommandBuffer::RegShadow& regs) {
    bool forgot = false;
    using namespace a6xx;
    const std::vector<uint32_t>& w = from.words();
    const uint32_t invalidate = registerOffset(*chipInfo(from.chipId()), Register::HLSQ_INVALIDATE_CMD);
    // (the program the draw before had, in this stream: its invalidate and preloads left out -- programPart)
    static thread_local std::vector<uint32_t> program;
    programPart(w, &program);
    const bool sameProgram = !program.empty() && program == regs.program;
    to.packet(pm4::kNop, nullptr, 0);
    for (size_t i = 0; i < w.size();) {
        pm4::Header h = render::ownHeader(w[i]);
        if (h.kind == pm4::Header::kRegisters) {
            uint32_t runStart = 0, runLen = 0;
            for (uint32_t k = 0; k < h.count; k++) {
                const uint32_t reg = h.reg + k, value = w[i + 1 + k];
                const bool same = (regs.hold(reg, value) && reg != invalidate) || (sameProgram && reg == invalidate);
                if (!same) {
                    if (runLen == 0) runStart = k;
                    runLen++;
                } else if (runLen != 0) {
                    to.registers(h.reg + runStart, &w[i + 1 + runStart], runLen);
                    runLen = 0;
                }
            }
            if (runLen != 0) to.registers(h.reg + runStart, &w[i + 1 + runStart], runLen);
        } else {
            switch (h.opcode) {
            case pm4::kNop: case CP_WAIT_MEM_GTE: case CP_SKIP_IB2_ENABLE_GLOBAL: case CP_WAIT_FOR_IDLE: case CP_LOAD_STATE6_GEOM:
            case CP_LOAD_STATE6_FRAG: case CP_LOAD_STATE6: case CP_DRAW_INDX_OFFSET: case CP_DRAW_INDIRECT_MULTI: case CP_WAIT_REG_MEM:
            case CP_EVENT_WRITE: case CP_SET_MODE: case CP_SET_VISIBILITY_OVERRIDE: case CP_SET_MARKER: case CP_REG_TO_MEM:
            case pm4::kMemcpy: case pm4::kWaitMemWrites: case pm4::kWaitForMe:
                break;
            default:
                regs.clear();   // (CP_SET_DRAW_STATE and the like: what the registers hold is no longer known here)
                forgot = true;
                break;
            }
            if (!(sameProgram && h.count != 0 && programLoad(h.opcode, w[i + 1]))) to.packet(h.opcode, h.count ? &w[i + 1] : nullptr, h.count);
        }
        i += 1 + h.count;
    }
    if (!forgot) regs.program = program;
    return forgot;
}

// What the draws of tiled passes cost in words, for a diagnostic (hakios_metal_draw_stats: the plug-in prints them with
// metal_fps=sample): relaxed counters, read and cleared by whoever asks
namespace drawstats {
std::atomic<uint64_t> draws{0}, wordsIn{0}, regPackets{0}, regPacketsKept{0}, regsHeld{0}, hintMisses{0}, groupsSeen{0},
    groupsSameSeg{0}, groupsSameContent{0}, groupsBuilt{0}, wordsToGpu{0}, joined{0}, contentWords{0};
std::atomic<uint64_t> builtBy[8], wordsBy[8], segWordsBy[8];   // (by group: built, their contents' words, the draw's own words in them)
std::atomic<uint64_t> staticOverlap{0};   // (registers a draw's other words wrote that its static group holds: must stay 0)
// (kGmemVerifyStatics: draws whose static group was found by the key, those whose own static words differed from the
// group's, and the first difference since it was last read)
std::atomic<uint64_t> staticChecked{0}, staticMismatch{0};
std::mutex staticMismatchLock;
std::string staticMismatchFirst;
uint32_t changed[0x10000];   // (how often each register's packet was kept: a value it did not hold; races are of no matter here)
uint32_t loads[256];         // (and the loads by opcode, state block and type: CP_LOAD_STATE6's word 0 bits 18-21 and 14-15)
}  // namespace drawstats

namespace {
// The draw-state group of a register a draw writes (CommandBuffer::appendGrouped): the program (programPart: the
// invalidate, the stages' configuration, their code's preloads) first -- set only when the program changes, and then
// the resources' with it --, the rest of the stages' (SP_*, TPL1_*, HLSQ_*, with the constants', textures' and
// samplers' loads), the rasterizer's (GRAS_*), the colour and depth blocks' (RB_*), the varyings' (VPC_*), the
// primitives' and the vertex fetch's (PC_*, VFD_*), the rest. The command processor runs the groups set for a draw in
// the order of their ids. A group is set again only when what it holds changes: most draws of a pass change the
// resources' (their tables) and the vertex fetch's, and little else.
uint32_t drawGroupOf(uint32_t reg, bool oneProgram = false) {
    if (programRegister(reg)) return oneProgram ? 1 : 0;
    if (reg >= 0xa800 && reg < 0xc000) return 1;
    if (reg >= 0x8000 && reg < 0x8800) return 2;
    if (reg >= 0x8800 && reg < 0x9000) return 3;
    if (reg >= 0x9000 && reg < 0x9800) return 4;
    if (reg >= 0x9800 && reg < 0xa800) return 5;
    return 6;
}
}  // namespace

constexpr uint32_t kGroupedFromTiles = 8;   // (CommandBuffer::draw: a pass of fewer tiles keeps its draws' state inline)
constexpr uint32_t kDrawGroupModes = a6xx::CP_SET_DRAW_STATE__0_BINNING | a6xx::CP_SET_DRAW_STATE__0_GMEM | a6xx::CP_SET_DRAW_STATE__0_SYSMEM;

// appendDeduped for a pass in tiles: the draw's registers and loads go into draw-state groups (OpenPass::DrawGroup), and
// what the tiles read for the draw is a CP_SET_DRAW_STATE naming the groups that changed, then the draw. The command
// processor runs a group's words only when a draw it does not skip comes (the firmware skips the draw states of a
// draw it skips: tu_cmd_buffer.cc's note on draws of no instances), so a tile the draw misses (the binning pass's
// visibility, USE_VISIBILITY) costs it some ten words, not the draw's hundred-odd. Read again in every tile, the draws'
// own words were 29% of Maps' 4x pass of 112 tiles: 3.6 ms of 12.5 when they were read twice (mapsab3, 26.11). A group
// holds all of its registers -- those this draw leaves out (a joined draw of the same static state writes fewer) as
// the pass's last values --, since only the last group set before a drawn draw is run. Packets the registers are not
// safe across (anything but a draw's own: waits, events, markers, loads, draws) have every group set again.
bool CommandBuffer::appendGrouped(pm4::Stream& to, const pm4::Stream& from, const StaticUse* su) {
    using namespace a6xx;
    OpenPass& p = *open_;
    const bool oneProgram = (gmemOff_ & kGmemGroupsOneProgram) != 0, allDirty = (gmemOff_ & kGmemGroupsAllDirty) != 0;
    static thread_local pm4::Stream seg[OpenPass::kDrawGroups], content;
    static thread_local std::vector<uint32_t> wrote[OpenPass::kDrawGroups];
    /*
     * A draw's words hold all of its state, and the draw before's mostly the same: CoreAnimation's draws of a pass differ
     * in a vertex buffer's address, a texture, a constant or two. Taking every register of every draw apart into the
     * groups was a fifth of backboardd's processor time while the home screen's pages moved or Control Center opened
     * (27.11, ~20 of the 32 us a draw cost). A register packet whose every value the groups' registers hold already
     * changes nothing: in the contents those registers come among the ones the draw leaves out, with the same values --
     * as a joined draw's registers it does not write do. So such a packet is left out, and a group no other word of the
     * draw touches is not built again. What the groups hold is looked up in a copy indexed by register, the encoding
     * thread's (thread_local; MIRROR.gen marks the entries of a pass: a pass taken up on another thread, or a new one,
     * gets a new mark -- 64 bits, never reused). Never the program's registers: their order is part of the program
     * (HLSQ_INVALIDATE_CMD, written again, is a command).
     */
    static constexpr uint32_t kMirrored = 0x10000;
    // (a register's value and its pass's mark side by side, 8 bytes: one cache line for both where two arrays of 256 and
    // 512 KB took two -- the packet check was a fifth of appendGrouped's time on the phone, smp6. The marks are this
    // thread's own count of passes, 32 bits: at its wrap every entry is cleared, so an old pass's never passes for a new one's)
    struct Slot {
        uint32_t value, gen;
    };
    struct Mirror {
        std::vector<Slot> slot = std::vector<Slot>(kMirrored, Slot{0, 0});
        uint32_t last = 0;
        uint32_t newGen() {
            if (++last == 0) {
                std::fill(slot.begin(), slot.end(), Slot{0, 0});
                last = 1;
            }
            return last;
        }
    };
    static thread_local Mirror mirror;
    if (p.groupMirror != &mirror || p.groupGen == 0) {
        p.groupMirror = &mirror;
        p.groupGen = mirror.newGen();
    }
    const uint32_t gen = uint32_t(p.groupGen);
    bool forgot = false;
    for (uint32_t g = 0; g < OpenPass::kDrawGroups; g++) {
        seg[g].clear();
        wrote[g].clear();
    }
    auto hold = [&](uint32_t g, uint32_t reg, uint32_t value) {
        OpenPass::DrawGroup& G = p.groups[g];
        size_t i = G.hint;
        drawstats::regsHeld.fetch_add(1, std::memory_order_relaxed);
        // (a few places on first: a draw writes its registers in order, but leaves out some the group holds -- 36 of a
        // CoreAnimation draw's 64 missed the place right after the last, and each then searched the whole group)
        size_t near = i;
        while (near < G.regs.size() && near < i + 8 && G.regs[near] < reg) near++;
        if (near < G.regs.size() && G.regs[near] == reg) i = near;
        if (i < G.regs.size() && G.regs[i] == reg) {
            G.values[i] = value;
        } else {
            drawstats::hintMisses.fetch_add(1, std::memory_order_relaxed);
            auto it = std::lower_bound(G.regs.begin(), G.regs.end(), reg);
            i = size_t(it - G.regs.begin());
            if (it == G.regs.end() || *it != reg) {
                G.regs.insert(it, reg);
                G.values.insert(G.values.begin() + ptrdiff_t(i), value);
            } else {
                G.values[i] = value;
            }
        }
        G.hint = i + 1;
        wrote[g].push_back(reg);
        if (reg < kMirrored && !programRegister(reg)) mirror.slot[reg] = Slot{value, gen};
    };
    auto reemit = [&](pm4::Stream& into, const std::vector<uint32_t>& w) {
        for (size_t i = 0; i < w.size();) {
            const pm4::Header h = render::ownHeader(w[i]);
            if (h.kind == pm4::Header::kRegisters) into.registers(h.reg, &w[i + 1], h.count);
            else into.packet(h.opcode, h.count ? &w[i + 1] : nullptr, h.count);
            i += 1 + h.count;
        }
    };
    /*
     * Where a group's words go: the rest of the group slab, as groupPiece takes it, without a Piece -- its shared_ptr's
     * release, an acquire-release atomic, came right after the copy into write-combined memory and waited for those
     * writes to leave: an eighth of appendGrouped's time on the phone (smp6). A slab of its own when this one is full, or a
     * group too large for one, through groupPiece (command.cpp's kSlabBytes and kPieceAlign: 256 KB and 256 bytes).
     */
    auto groupWords = [&](const std::vector<uint32_t>& c, uint64_t* gpu, uint8_t** cpuOut = nullptr) -> bool {
        constexpr uint64_t kGroupSlabBytes = 256 * 1024, kGroupAlign = 256;
        const uint64_t bytes = (4 * c.size() + kGroupAlign - 1) & ~(kGroupAlign - 1);
        uint8_t* cpu = nullptr;
        if (groupSlab_ != nullptr && bytes <= kGroupSlabBytes / 4 && groupSlabUsed_ <= kGroupSlabBytes && kGroupSlabBytes - groupSlabUsed_ >= bytes &&
            groupSlab_->length() >= kGroupSlabBytes) {
            *gpu = groupSlab_->gpuAddress() + groupSlabUsed_;
            cpu = static_cast<uint8_t*>(groupSlab_->contents()) + groupSlabUsed_;
            groupSlabUsed_ += bytes;
        } else {
            Piece at;
            std::string why;
            if (!groupPiece(4 * c.size(), &at, &why)) {
                fail("no memory for a draw-state group: " + why);
                return false;
            }
            *gpu = at.gpuAddress();
            cpu = at.contents();
        }
        std::memcpy(cpu, c.data(), 4 * c.size());
        if (cpuOut != nullptr) *cpuOut = cpu;
        return true;
    };
    /*
     * The draw's static state (render::encodeInPass's STATICS): group 0 whole, the program's and the pass's alone, made
     * into a group once a pass for each kind of draw and set again by its address whenever a draw of another kind came
     * between -- CoreAnimation's draws take turns among a few programs, and building their program group, and the
     * colour, raster and varying groups their programs changed, for every draw was most of a draw call's time
     * (metal_fps=sample, 28.11: 4.4 groups and 270 words a draw rebuilt for some 64 registers that changed). The
     * other groups never hold a register of it: encodeDraw writes those into STATICS alone.
     */
    uint64_t staticGpu = 0;
    uint8_t* staticCpu = nullptr;
    uint32_t staticCount = 0;
    const std::vector<uint32_t>* staticMark = nullptr;
    if (su != nullptr) {
        if (su->found >= 0 && (gmemOff_ & kGmemStaticsNewCopy) && p.statics[size_t(su->found)].gpu != p.staticSet) {
            // (the bisect's new copy: the found group's words again, at a new address -- once a switch to it)
            OpenPass::StaticGroup& e = p.statics[size_t(su->found)];
            staticCount = e.words;
            if (e.lastCopy != 0 && e.lastCopy == p.staticSet) {
                staticGpu = e.lastCopy;
            } else {
                std::vector<uint32_t> again(e.words);
                std::memcpy(again.data(), reinterpret_cast<const void*>(e.cpu), 4ull * e.words);
                if (!groupWords(again, &staticGpu)) return true;
                e.lastCopy = staticGpu;
            }
        } else if (su->found >= 0) {
            const OpenPass::StaticGroup& e = p.statics[size_t(su->found)];
            staticGpu = e.gpu;
            staticCount = e.words;
        } else if (su->words != nullptr && su->words->size() != 0) {
            // (the registers it holds marked for the pass, this thread's: the other groups must never write one)
            static thread_local std::vector<uint32_t> mark(kMirrored, 0);
            const std::vector<uint32_t>& sw = su->words->words();
            for (size_t i = 0; i < sw.size();) {
                const pm4::Header h = render::ownHeader(sw[i]);
                if (h.kind == pm4::Header::kRegisters) {
                    for (uint32_t k = 0; k < h.count; k++) {
                        if (h.reg + k < kMirrored) mark[h.reg + k] = gen;
                    }
                }
                i += 1 + h.count;
            }
            staticMark = &mark;
            if (!groupWords(su->words->words(), &staticGpu, &staticCpu)) return true;
            staticCount = uint32_t(su->words->size());
            p.statics.push_back(OpenPass::StaticGroup{su->hash, *su->key, staticGpu, staticCount,
                                                      (gmemOff_ & kGmemVerifyStatics) ? su->words->words() : std::vector<uint32_t>{},
                                                      reinterpret_cast<uintptr_t>(staticCpu)});
            drawstats::wordsToGpu.fetch_add(staticCount, std::memory_order_relaxed);
        }
    }
    // the groups the draw changes set, before it
    auto setGroups = [&]() -> bool {
        uint32_t entries[3 * OpenPass::kDrawGroups + 3], n = 0;
        if (staticGpu != 0 && (staticGpu != p.staticSet || (gmemOff_ & kGmemStaticsEveryDraw))) {
            // (DIRTY: it loads the program's code and immediates, as the program group's did; the resources' group is set
            // again after it below, as after a program group)
            entries[n++] = setDrawState0(staticCount, kDrawGroupModes | CP_SET_DRAW_STATE__0_DIRTY, 0);
            entries[n++] = uint32_t(staticGpu);
            entries[n++] = uint32_t(staticGpu >> 32);
            p.staticSet = staticGpu;
            /*
             * Group 0 holds the static group now, not the program group the draw before may have set: that one is to be
             * set again before the next draw that has none -- not taken for still there because its words are the same.
             * And the other way round below: a program group set takes group 0 from the static group. Without both, a
             * pass whose draws took turns with and without a static group (RenderBox's large text: its path and
             * accumulator draws) ran draws with another draw's program and state -- the weather widget's temperature and
             * its lines under it not drawn at all in WidgetRenderer (30.11; metal_gmem_off's NoStatics brought them back).
             */
            p.groups[0].last.clear();
            if (gmemOff_ & kGmemStaticsAllAfter) {
                for (uint32_t g = 1; g < OpenPass::kDrawGroups; g++) {
                    p.groups[g].last.clear();
                    p.groups[g].lastSeg.clear();
                }
            }
            drawstats::builtBy[7].fetch_add(1, std::memory_order_relaxed);
        }
        for (uint32_t g = 0; g < OpenPass::kDrawGroups; g++) {
            OpenPass::DrawGroup& G = p.groups[g];
            // (a program set anew invalidates what the stages had loaded: the resources' group set again after it, as
            // turnip's DIRTY shader states are, whatever it holds)
            if (g == 1 && n != 0 && entries[0] >> CP_SET_DRAW_STATE__0_GROUP_ID__SHIFT == 0) G.last.clear();
            /*
             * The same words as the draw before wrote here: then the same registers, so the rest of the group (those it
             * leaves out) are as they were when the group was last built -- only a draw's own words change a group's
             * registers, and the draw before's were these --, and the contents would come out as G.last. Most draws of
             * a pass write all of their state again and change one or two groups of the seven: building and comparing
             * every group for each of them was a fifth of backboardd's time while Control Center opened (27.11).
             */
            const std::vector<uint32_t>& segWords = seg[g].words();
            drawstats::groupsSeen.fetch_add(1, std::memory_order_relaxed);
            if (!G.last.empty() && segWords == G.lastSeg) {
                drawstats::groupsSameSeg.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            G.lastSeg = segWords;
            if (seg[g].size() == 0 && (!G.last.empty() || G.regs.empty())) continue;
            // the registers of the group this draw left out, as the pass last had them, then the draw's own words
            std::vector<uint32_t>& W = wrote[g];
            if (!std::is_sorted(W.begin(), W.end())) std::sort(W.begin(), W.end());
            content.clear();
            // (G.regs is sorted too, and asked in order: the place in W only moves on -- a binary search for each of the
            // group's registers was the hottest loop of a draw call, smp2)
            size_t wi = 0;
            auto written = [&](uint32_t r) {
                while (wi < W.size() && W[wi] < r) wi++;
                return wi < W.size() && W[wi] == r;
            };
            for (size_t i = 0; i < G.regs.size();) {
                if (written(G.regs[i])) {
                    i++;
                    continue;
                }
                size_t j = i + 1;
                while (j < G.regs.size() && G.regs[j] == G.regs[j - 1] + 1 && !written(G.regs[j])) j++;
                content.registers(G.regs[i], &G.values[i], uint32_t(j - i));
                i = j;
            }
            reemit(content, seg[g].words());
            const std::vector<uint32_t>& c = content.words();
            drawstats::contentWords.fetch_add(c.size(), std::memory_order_relaxed);
            if (c.empty() || c == G.last) {
                drawstats::groupsSameContent.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            drawstats::groupsBuilt.fetch_add(1, std::memory_order_relaxed);
            drawstats::wordsToGpu.fetch_add(c.size(), std::memory_order_relaxed);
            drawstats::builtBy[g].fetch_add(1, std::memory_order_relaxed);
            drawstats::wordsBy[g].fetch_add(c.size(), std::memory_order_relaxed);
            drawstats::segWordsBy[g].fetch_add(G.lastSeg.size(), std::memory_order_relaxed);
            /*
             * Where the group's words go: the rest of the group slab, as groupPiece takes it, without a Piece -- its
             * shared_ptr's release, an acquire-release atomic, came right after the copy into write-combined memory and
             * waited for those writes to leave: an eighth of appendGrouped's time on the phone (smp6). A slab of its own
             * when this one is full, or a group too large for one, through groupPiece (command.cpp's kSlabBytes and
             * kPieceAlign: 256 KB and 256 bytes).
             */
            uint64_t gpu = 0;
            if (!groupWords(c, &gpu)) return false;
            G.last = c;
            if (g == 0) p.staticSet = 0;   // (group 0 is the program group's now: a static group is set again, above)
            // (DIRTY on the programs': it loads state, which runs again however the group was set before -- turnip's)
            entries[n++] = setDrawState0(uint32_t(c.size()), kDrawGroupModes | (g <= 1 || allDirty ? CP_SET_DRAW_STATE__0_DIRTY : 0u), g);
            entries[n++] = uint32_t(gpu);
            entries[n++] = uint32_t(gpu >> 32);
        }
        if (n != 0) to.packet(CP_SET_DRAW_STATE, entries, n);
        for (uint32_t g = 0; g < OpenPass::kDrawGroups; g++) {
            seg[g].clear();
            wrote[g].clear();
        }
        return true;
    };
    const std::vector<uint32_t>& w = from.words();
    drawstats::draws.fetch_add(1, std::memory_order_relaxed);
    drawstats::wordsIn.fetch_add(w.size(), std::memory_order_relaxed);
    to.packet(pm4::kNop, nullptr, 0);
    for (size_t i = 0; i < w.size();) {
        const pm4::Header h = render::ownHeader(w[i]);
        if (h.kind == pm4::Header::kRegisters) drawstats::regPackets.fetch_add(1, std::memory_order_relaxed);
        if (h.kind == pm4::Header::kRegisters && h.count != 0 && h.reg + h.count <= kMirrored) {
            uint32_t k = 0;
            const Slot* m = &mirror.slot[h.reg];
            while (k < h.count && m[k].gen == gen && m[k].value == w[i + 1 + k]) k++;
            if (k == h.count) {
                i += 1 + h.count;
                continue;
            }
            drawstats::regPacketsKept.fetch_add(1, std::memory_order_relaxed);
            for (uint32_t q = k; q < h.count; q++) {
                if (!(m[q].gen == gen && m[q].value == w[i + 1 + q])) drawstats::changed[h.reg + q]++;
            }
        }
        if (h.kind == pm4::Header::kRegisters) {
            if (staticMark != nullptr) {
                for (uint32_t k = 0; k < h.count; k++) {
                    if (h.reg + k < kMirrored && (*staticMark)[h.reg + k] == gen) drawstats::staticOverlap.fetch_add(1, std::memory_order_relaxed);
                }
            }
            for (uint32_t k = 0; k < h.count;) {
                const uint32_t g = drawGroupOf(h.reg + k, oneProgram);
                uint32_t n = 1;
                while (k + n < h.count && drawGroupOf(h.reg + k + n, oneProgram) == g) n++;
                seg[g].registers(h.reg + k, &w[i + 1 + k], n);
                for (uint32_t j = 0; j < n; j++) hold(g, h.reg + k + j, w[i + 1 + k + j]);
                k += n;
            }
        } else if (h.opcode == CP_LOAD_STATE6 || h.opcode == CP_LOAD_STATE6_GEOM || h.opcode == CP_LOAD_STATE6_FRAG) {
            if (h.count != 0) drawstats::loads[((h.opcode & 3) << 6) | (((w[i + 1] >> 18) & 0xf) << 2) | ((w[i + 1] >> 14) & 3)]++;
            seg[h.count != 0 && programLoad(h.opcode, w[i + 1]) && !oneProgram ? 0 : 1].packet(h.opcode, h.count ? &w[i + 1] : nullptr, h.count);
        } else if (h.opcode == CP_DRAW_INDX_OFFSET || h.opcode == CP_DRAW_INDIRECT_MULTI) {
            if (!setGroups()) return true;
            to.packet(h.opcode, h.count ? &w[i + 1] : nullptr, h.count);
        } else {
            switch (h.opcode) {
            case pm4::kNop: case CP_WAIT_MEM_GTE: case CP_SKIP_IB2_ENABLE_GLOBAL: case CP_WAIT_FOR_IDLE: case CP_WAIT_REG_MEM:
            case CP_EVENT_WRITE: case CP_SET_MODE: case CP_SET_VISIBILITY_OVERRIDE: case CP_SET_MARKER: case CP_REG_TO_MEM:
            case pm4::kMemcpy: case pm4::kWaitMemWrites: case pm4::kWaitForMe:
                break;
            default:
                // (what the registers hold is no longer known here: every group set again before the next draw)
                for (uint32_t g = 0; g < OpenPass::kDrawGroups; g++) p.groups[g].last.clear();
                p.staticSet = 0;
                forgot = true;
                break;
            }
            to.packet(h.opcode, h.count ? &w[i + 1] : nullptr, h.count);
        }
        i += 1 + h.count;
    }
    // (state after the last draw: in the groups' registers already, set again before the next draw)
    for (uint32_t g = 0; g < OpenPass::kDrawGroups; g++) {
        if (seg[g].size() != 0) p.groups[g].last.clear();
    }
    return forgot;
}

bool CommandBuffer::draw(const Program& program, const RenderPass& pass, const Draw& d, const Bindings& vsBindings, const Bindings& fsBindings,
                         const render::Options& requested) {
    // (the A730 draws in sysmem only until GMEM has its own ladder step: render::encodeDraw refuses a tile there)
    const bool a730 = stream_.chipId() == kChipA730.id;   // (not asked of the kernel each draw: once the GPU is stopped it answers 0, and an A730 draw went the A6xx way into a GMEM plan its stream refuses)
    render::Options options = requested;
    // Rewriting equal state can trigger work on gen7 (early preambles among it). The A6xx shadow does not model
    // those side effects: A730 probe 9r corrupts its joined draws with deduplication, and is exact without it.
    // Keep every draw's state until the gen7 shadow has its own hardware validation.
    if (a730) options.dedupRegs = false;
    const bool cheap = cheapBreaks() && options.batchStart && options.ccuCntl && !options.ccuConcurrentResolve &&
                       !options.tailTimestampBit && options.tailCcuFlush && options.tailDepthFlush &&
                       options.tailCacheFlush && !options.tailRbDone;
    if (cheap) options.fbReadSysmemLight = true;
    if (status_ > kEnqueued) {
        return fail("draw after commit");
    }
    drawprof::Clock clock;
    // A compressed texture whose rows this processor changed since the GPU last copied them in (Texture::staging): the
    // copy first, by the 2D engine into the UBWC layout, in a pass of its own before this draw's
    if (!freshen(vsBindings, options) || !freshen(fsBindings, options)) return false;
    std::string why;
    const ProgramMemo::StaticInfo* si = program.memo != nullptr ? &render::staticInfoOf(program) : nullptr;
    // the null texture's slot is the front end's, not the application's: the queue's texture goes there, over anything
    // bound at that index (an application cannot know the index, so whatever it bound there was not meant for it)
    Bindings vsWithNull, fsWithNull;
    const Bindings* vsb = &vsBindings;
    const Bindings* fsb = &fsBindings;
    std::shared_ptr<Texture> null;
    // And so does a sampled slot the application left empty: an uber shader (chronod's widget renderer) declares
    // textures that the branches a given draw takes never read, and Metal lets such a slot go unbound. What a read of
    // it gives is undefined in Metal; here it is the null texture's zero, as Apple's GPUs answer. Both stages alike.
    for (const auto& [k, given, with, at] : {std::tuple<const Kernel*, const Bindings*, Bindings*, const Bindings**>{&program.vs.k, &vsBindings, &vsWithNull, &vsb},
                                             {&program.fs.k, &fsBindings, &fsWithNull, &fsb}}) {
        for (uint32_t i = 0; i < kMaxDrawTextureSlots && i < k->numTextureSlots; i++) {
            const KernelTexture& kt = k->textures[i];
            if (kt.kind != kTexSampled || kt.fbTarget != 0) continue;
            const bool unbound = i >= given->textures.size() || given->textures[i] == nullptr;
            const bool measured = nullFsTextures_ && k == &program.fs.k;   // (setNullFsTextures: what a draw costs without its reads)
            if (!kt.isNull && !unbound && !measured) continue;
            if (null == nullptr && (null = queue_.nullTexture(&why)) == nullptr) {
                return fail(std::string("no null texture: ") + why);
            }
            if (*at != with) {
                *with = *given;
                *at = with;
            }
            if (with->textures.size() <= i) with->textures.resize(i + 1, nullptr);
            with->textures[i] = null.get();
            if (!kt.isNull) with->nullMask |= 1u << i;
        }
    }
    // private memory is the queue's too: a stage that wants some is given the queue's buffer, which the submission
    // names for writing (the stage spills into it)
    if (!si || si->hasVsPvtMem || si->hasFsPvtMem) {
        for (const auto& [k, from, to] : {std::tuple<const Kernel*, const Bindings**, Bindings*>{&program.vs.k, &vsb, &vsWithNull}, {&program.fs.k, &fsb, &fsWithNull}}) {
            if (k->pvtmemSize == 0) continue;
            PrivateMemory pm;
            std::shared_ptr<Buffer> scratch = queue_.privateMemory(k->pvtmemSize, k->pvtmemPerWave, &pm, &why);
            if (scratch == nullptr) {
                return fail(std::string("no private memory: ") + why);
            }
            if (*from != to) {
                *to = **from;
                *from = to;
            }
            to->privateMemory = pm;
            useOnce(*scratch, true);
        }
    }
    clock.mark(drawprof::kNulls);
    // the two programs' words, once per command buffer (and cached per-queue in ProgramMemo)
    const uint64_t missesBefore = drawprof::counts[drawprof::kProgramMisses];
    uint64_t vsProgram = 0, fsProgram = 0;
    const uint32_t vsW0 = program.vs.k.numWords != 0 ? program.vs.k.words[0] : 0;
    const uint32_t vsWL = program.vs.k.numWords != 0 ? program.vs.k.words[program.vs.k.numWords - 1] : 0;
    const uint32_t fsW0 = program.fs.k.numWords != 0 ? program.fs.k.words[0] : 0;
    const uint32_t fsWL = program.fs.k.numWords != 0 ? program.fs.k.words[program.fs.k.numWords - 1] : 0;
    if (program.memo != nullptr && bindingsOnce() && program.memo.get() == lastProgMemo_ &&
        program.vs.k.words == lastVsWords_ && program.vs.k.numWords == lastVsNum_ &&
        program.fs.k.words == lastFsWords_ && program.fs.k.numWords == lastFsNum_ &&
        vsW0 == lastVsWord0_ && vsWL == lastVsWordLast_ && fsW0 == lastFsWord0_ && fsWL == lastFsWordLast_) {
        vsProgram = lastVsAddr_;
        fsProgram = lastFsAddr_;
    } else {
        vsProgram = programAddress(program.vs.k, program.memo.get(), false, &why);
        if (vsProgram == 0) {
            return fail(std::string("no memory for the vertex program: ") + why);
        }
        fsProgram = programAddress(program.fs.k, program.memo.get(), true, &why);
        if (fsProgram == 0) {
            return fail(std::string("no memory for the fragment program: ") + why);
        }
        if (program.memo != nullptr && bindingsOnce()) {
            lastProgMemo_ = program.memo.get();
            lastVsWords_ = program.vs.k.words;
            lastVsNum_ = program.vs.k.numWords;
            lastFsWords_ = program.fs.k.words;
            lastFsNum_ = program.fs.k.numWords;
            lastVsWord0_ = vsW0;
            lastVsWordLast_ = vsWL;
            lastFsWord0_ = fsW0;
            lastFsWordLast_ = fsWL;
            lastVsAddr_ = vsProgram;
            lastFsAddr_ = fsProgram;
        }
    }
    clock.mark(drawprof::counts[drawprof::kProgramMisses] != missesBefore ? drawprof::kProgramMiss : drawprof::kProgramHit);
    // A draw into the open pass's attachments joins it: no batch start, no pass begin and no tail of its own, which a
    // pass per draw spent on every draw (the CCU flush and the cache flush waited for, each time). It joins when the
    // attachments are the same textures, it asks for no Clear (a Clear begins a pass), and the options are the same.
    bool joins = open_ != nullptr && open_->pass.color0 == pass.color0 && open_->pass.level == pass.level && open_->pass.slice == pass.slice &&
                 open_->pass.depth == pass.depth && open_->pass.depthLevel == pass.depthLevel && open_->pass.depthSlice == pass.depthSlice &&
                 open_->pass.stencil == pass.stencil && !(pass.stencil != nullptr && pass.stencilLoad == LoadAction::kClear) &&
                 pass.load != LoadAction::kClear &&
                 !(pass.depth != nullptr && pass.depthLoad == LoadAction::kClear) && pass.store == open_->pass.store &&
                 pass.depthStore == open_->pass.depthStore && pass.resolve == open_->pass.resolve && pass.resolveLevel == open_->pass.resolveLevel &&
                 std::memcmp(&open_->options, &options, sizeof options) == 0;
    for (uint32_t i = 0; joins && i < kMaxColorOutputs - 1; i++) {
        const ColorAttachment &a = pass.more[i], &b = open_->pass.more[i];
        joins = a.texture == b.texture && a.level == b.level && a.slice == b.slice && a.store == b.store && a.resolve == b.resolve &&
                a.resolveLevel == b.resolveLevel && (a.texture == nullptr || a.load != LoadAction::kClear);
    }
    const bool alreadySysmem = joins && !open_->gmem && !open_->dual;
    std::string gmemWhy;
    bool tileable = false;
    uint32_t needs = 0;
    if (!alreadySysmem && options.gmem && gmem_) {
        auto gmemOkFast = [&]() -> bool {
            if ((program.vs.k.numSsbos != 0 && (program.ssboWrites & 1)) || (program.fs.k.numSsbos != 0 && (program.ssboWrites & 2))) {
                gmemWhy = "a stage that writes its device buffers: replayed per tile it would write them per tile";
                return false;
            }
            if (si != nullptr) {
                if (si->hasImage) {
                    gmemWhy = "a stage that writes a texture";
                    return false;
                }
            } else {
                for (const Stage* s : {&program.vs, &program.fs}) {
                    for (uint32_t i = 0; i < kMaxTextureSlots && i < s->k.numTextureSlots; i++) {
                        if (s->k.textures[i].kind == kTexImage) {
                            gmemWhy = "a stage that writes a texture";
                            return false;
                        }
                    }
                }
            }
            if (d.visibilityMode != 0) {
                gmemWhy = "a visibility result: the tiles would count each sample once a tile";
                return false;
            }
            if (joins) {
                for (const Bindings* b : {vsb, fsb}) {
                    for (const Texture* t : b->textures) {
                        if (t == nullptr) continue;
                        const Buffer* tb = t->buffer().get();
                        for (uint32_t i = 0; i < open_->passAttachCount; i++) {
                            if (tb == open_->passAttachBufs[i]) {
                                return render::gmemDrawOk(program, pass, d, *vsb, *fsb, &gmemWhy);
                            }
                        }
                    }
                }
                return true;
            }
            return render::gmemDrawOk(program, pass, d, *vsb, *fsb, &gmemWhy);
        };
        tileable = gmemOkFast();
        needs = render::drawnAttachments(program, pass) | (si != nullptr ? si->fbReadMask : render::gmemNeeds(program, pass));
    }
    const bool missed = tileable && joins && open_->gmem && (needs & open_->plan.unplanned) != 0;
    if (missed) {
        open_->missed |= needs & open_->plan.unplanned;
        gmemWhy = "a draw into attachments " + std::to_string(needs & open_->plan.unplanned) + ", which the pass's like had not touched: no bin";
    }
    if (joins && open_->dual && !tileable) {
        // (recorded both ways: the pass goes on in sysmem, what it has so far onto the stream)
        gmemWhy_ = gmemWhy;
        appendStream(stream_, open_->sysStream);
        open_->sysStream.clear();
        open_->bodies.clear();
        open_->dual = open_->gmem = false;
        std::swap(open_->drawState, open_->sysDrawState);
        if (open_->sysDrawState != nullptr) open_->sysDrawState->reset();
        if (open_->cheap) {
            if (open_->pass.color0 != nullptr) markCcuColorWrite(*open_->pass.color0, open_->pass.level, open_->pass.slice);
            for (const ColorAttachment& a : open_->pass.more) {
                if (a.texture != nullptr) markCcuColorWrite(*a.texture, a.level, a.slice);
            }
            if (open_->pass.depth != nullptr) {
                markCcuDepthWrite(&open_->pass.depth->buffer()->bo());
                drawsNeedEndDepth_ = true;
            }
            if (open_->pass.stencil != nullptr && open_->pass.stencil != open_->pass.depth) {
                markCcuDepthWrite(&open_->pass.stencil->buffer()->bo());
                drawsNeedEndDepth_ = true;
            }
            drawsNeedEndCcu_ = true;
            workNeedsEndCache_ = true;
        }
    }
    if (joins && open_->gmem && (!tileable || missed)) {
        gmemWhy_ = gmemWhy;
        joins = false;
        open_->goesOn = true;
    }
    if (!joins) {
        closePass();
    }
    const bool reopened = !joins && pass.color0 != nullptr && pass.load == LoadAction::kLoad &&
                          drawnTargets_.count(&pass.color0->buffer()->bo()) != 0;
    if (!joins && cheap && !ensureHwInit(&why)) {
        return fail(why);
    }
    render::GmemPlan plan;
    bool gmem = false, dual = false, promoted = false, tunedChoice = false;
    uint64_t tuneKey = 0, kind = 0;
    uint32_t ordinal = 0;
    uint32_t prefetchedLikely = ~0u;
    bool hasPrefetchedLikely = false;
    if (joins) {
        gmem = open_->gmem;
        dual = open_->dual;
        plan = open_->plan;
    } else if (options.gmem && gmem_) {
        gmem = render::gmemPlan(pass, &plan, &gmemWhy_, ~0u, stream_.chipId(), (gmemOff_ & kGmemSquareBins) != 0) && tileable;
        if (!tileable) gmemWhy_ = gmemWhy;
        if (gmem && plan.samples > 1) {
            // A multisample pass in tiles whatever its draws (turnip's fallback_use_bypass: never sysmem with MSAA): in
            // sysmem every sample goes through memory -- Maps' 4x pass, its screen's colour, depth and stencil, 34 ms a
            // frame, a full-screen draw 1 to 7 ms -- where in the bins they never leave the chip and the store writes
            // the resolved pixels alone
            kind = render::tuneKeyOf(pass);
            ordinal = ordinals_[kind]++;
        } else if (gmem && gmemMinDraws_ != 0) {
            // Both ways, unless this pass's like has had few draws for a while: then it is sysmem and recorded only so
            // (a light pass is most of CoreAnimation's, and recording each of its draws twice was 7.5 us a draw on the
            // phone). By the peak of its recent times, not the last: an animation's heavy passes come between light
            // ones of the same place, and judged by the last time, passes of 80 to 92 draws went to sysmem (the tour's
            // GPU time 2.98 s to 4.42). One that grows past the bar after all stays in sysmem this once.
            kind = render::tuneKeyOf(pass);
            ordinal = ordinals_[kind]++;
            uint32_t peak = 0, last = 0;
            queue_.passHistory(kind, ordinal, &peak, &last, &prefetchedLikely);
            hasPrefetchedLikely = true;
            // (and by what the GPU took for its like, either way: CommandQueue::likeVerdict; the key apart from the
            // tuned branch's below, whose keys have the draws' class in their low byte)
            const uint64_t like = (kind * 0x100000001b3ull ^ (uint64_t(ordinal) << 8 | 0xa5)) | 1;
            if (tuning_ && !(gmemOff_ & kGmemByDrawsAlone)) tuneKey = like;
            promoted = tuneKey != 0 && plan.samples <= 1 && queue_.likeVerdict(like) > 0;
            if (promoted) {
                // tiles alone: its like's times say so whatever its draws (the bar's other side, as below)
            } else if (peak != 0 && peak < gmemMinDraws_ / 2) {
                gmem = false;
                gmemWhy_ = "its like weighed " + std::to_string(peak) + " at most lately (draws, fetching ones weighted)";
            } else if (last >= gmemMinDraws_ && !(gmemOff_ & kGmemAlwaysDual)) {
            } else {
                dual = true;
            }
        } else if (gmem && tuning_) {
            kind = render::tuneKeyOf(pass);
            ordinal = ordinals_[kind]++;
            const uint32_t last = queue_.lastDraws(kind, ordinal);
            const uint32_t cls = last <= 1 ? 0 : last < 16 ? 1 : last < 64 ? 2 : last < 128 ? 3 : 4;
            tuneKey = (kind * 0x100000001b3ull ^ (uint64_t(ordinal) << 8 | cls)) | 1;
            gmem = queue_.preferGmem(tuneKey);
            tunedChoice = true;
        }
        // GMEM shared among the attachments the pass's like has touched lately, and those this draw needs and the pass
        // clears, rather than among all it has (gmemPlan's LIKELY). Not a pass with a depth or stencil: those live in the
        // bins alone (gmemPlan), and a draw into an attachment its like did not touch ends the tiles there -- what they
        // held of the depth is gone and its draws fail the depth test (RenderBox's icon passes in iconservicesagent)
        if (gmem && kind != 0 && pass.depth == nullptr && pass.stencil == nullptr && !(gmemOff_ & (kGmemEveryAttachment | kGmemNoLikely))) {
            uint32_t likely = hasPrefetchedLikely ? prefetchedLikely : queue_.likelyTouched(kind, ordinal), attached = 0;
            for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
                const Texture* t = i == 0 ? pass.color0 : pass.more[i - 1].texture;
                if (t == nullptr) continue;
                attached |= 1u << i;
                if ((i == 0 ? pass.load : pass.more[i - 1].load) == LoadAction::kClear) likely |= 1u << i;
            }
            likely |= needs;
            render::GmemPlan narrow;
            std::string unused;
            if ((attached & ~likely) != 0 && render::gmemPlan(pass, &narrow, &unused, likely, stream_.chipId(), (gmemOff_ & kGmemSquareBins) != 0)) plan = narrow;
        }
    }
    clock.mark(drawprof::kJoin);

    const bool useGroups = render::drawState() != 0 && (render::drawState() != 3 || (!gmem && !dual));
    Piece table;
    if (!useGroups) {
        const uint64_t slabsBefore = drawprof::counts[drawprof::kSlabsTaken];
        if (!piece(render::kTableBytes, &table, &why)) {
            return fail(std::string("no memory for the draw's table: ") + why);
        }
        clock.mark(drawprof::counts[drawprof::kSlabsTaken] != slabsBefore ? drawprof::kSlab : drawprof::kPiece);
    }

    const uint32_t chip = stream_.chipId();
    Piece passTable;
    pm4::Stream& body = drawBody_;
    pm4::Stream& bodySys = drawBodySys_;
    body.clear();
    if (dual) bodySys.clear();
    if (!joins) {
        const uint64_t passTableBytes = cheap ? 128u : render::kTableBytes;
        if (!piece(passTableBytes, &passTable, &why)) {
            return fail(std::string("no memory for the pass's table: ") + why);
        }
        if (gmem) {
            for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
                const Texture* t = i == 0 ? pass.color0 : pass.more[i - 1].texture;
                const LoadAction la = i == 0 ? pass.load : pass.more[i - 1].load;
                const double* cc = i == 0 ? pass.clearColor : pass.more[i - 1].clearColor;
                if (t != nullptr && la == LoadAction::kClear && render::gmemClearWords(t->info(), cc, gmemClearWords_[i])) gmemClears_ |= 1u << i;
            }
            // (a GMEM plan has the depth and stencil only in their bins: their Clear is there too)
            if (pass.depth != nullptr && pass.depthLoad == LoadAction::kClear) gmemClears_ |= 1u << render::kGmemClearDepthBit;
            if (pass.stencil != nullptr && pass.stencilLoad == LoadAction::kClear) gmemClears_ |= 1u << render::kGmemClearStencilBit;
        }
        render::Options beginOpts = options;
        if (cheap) {
            beginOpts.batchStart = false;
            beginOpts.ccuCntl = false;
        }
        if (drawHead_.chipId() != chip) drawHead_ = pm4::Stream(chip);
        drawHead_.clear();
        if (dual) {
            if (drawHeadSys_.chipId() != chip) drawHeadSys_ = pm4::Stream(chip);
            drawHeadSys_.clear();
        }
        if (!render::encodeBegin(drawHead_, pass, passTable.gpuAddress(), passTable.contents(), &why, beginOpts, gmemClears_, cheap && gmem && !dual) ||
            (dual && !render::encodeBegin(drawHeadSys_, pass, passTable.gpuAddress(), passTable.contents(), &why, beginOpts))) {
            gmemClears_ = 0;
            return refuseWork(why);
        }
    }
    render::Options encodeOptions = options;
    struct Groups final : render::StateGroups {
        CommandBuffer& cb;
        explicit Groups(CommandBuffer& c) : cb(c) {}
        bool persist(const uint32_t* words, uint32_t count, uint64_t* address, std::shared_ptr<Buffer>* holder, std::string* why) override {
            return cb.queue_.stateBlock(words, count, address, holder, why);
        }
        void use(const std::shared_ptr<Buffer>& holder) override {
            if (holder == nullptr || holder.get() == cb.groupsKept_) return;
            cb.groupsKept_ = holder.get();
            cb.useOnce(*holder, false);
            cb.keepOnce(holder);
        }
        bool place(const uint32_t* words, uint32_t count, uint64_t* address, std::string* why) override {
            uint8_t* cpu = nullptr;
            if (!cb.drawAlloc(4u * count, 64, address, &cpu, why)) return false;
            std::memcpy(cpu, words, 4ull * count);
            return true;
        }
        bool alloc(uint32_t bytes, uint32_t align, uint64_t* gpuAddr, uint8_t** cpuPtr, std::string* why) override {
            return cb.drawAlloc(bytes, align, gpuAddr, cpuPtr, why);
        }
    } groupSink(*this);
    groupSink.dirtyAll = useGroups && (!joins || !open_->grouped);
    groupSink.domain = queue_.serial();
    groupSink.passChecked = joins;
    if (useGroups) {
        groupSink.holeAddress = holeAddress(&why);
        if (groupSink.holeAddress == 0) {
            gmemClears_ = 0;
            return fail(why);
        }
        if (!joins) {
            if (draw0State_ == nullptr) draw0State_ = std::make_unique<render::PassDrawState>();
            else draw0State_->reset();
            if (dual) {
                if (sysDraw0State_ == nullptr) sysDraw0State_ = std::make_unique<render::PassDrawState>();
                else sysDraw0State_->reset();
            }
        } else {
            if (open_->drawState == nullptr) open_->drawState = std::make_unique<render::PassDrawState>();
            if (dual && open_->sysDrawState == nullptr) open_->sysDrawState = std::make_unique<render::PassDrawState>();
        }
        groupSink.passState = joins ? open_->drawState.get() : draw0State_.get();
    }
    std::vector<uint8_t> staticKey;
    if (options.dedupRegs && !useGroups) {
        staticKey.reserve(2 * sizeof(void*) + 3 * sizeof(uint32_t) + sizeof program.blend + sizeof program.moreBlend + sizeof encodeOptions);
        const void* ptrs[2] = {program.vs.k.words, program.fs.k.words};
        const uint32_t sizes[3] = {program.vs.k.numWords, program.fs.k.numWords, program.samples};
        auto add = [&](const void* p, size_t n) { staticKey.insert(staticKey.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n); };
        add(ptrs, sizeof ptrs);
        add(sizes, sizeof sizes);
        add(&program.blend, sizeof program.blend);
        add(program.moreBlend, sizeof program.moreBlend);
        add(&encodeOptions, sizeof encodeOptions);
    }
    /*
     * In a pass whose draws' state goes into draw-state groups, that state as a group of its own (appendGrouped's statics):
     * found by the key among the pass's, it is not encoded at all; else encoded apart, all of it, to be made one. Not for
     * a stage with private memory or device buffers (their state is in the draw's own table), a pass recorded both ways
     * (its sysmem words are the same draw's), or the groups' bisect switches.
     */
    const bool groupedNow = joins ? (open_->gmem && open_->grouped)
                                  : (gmem && plan.tiles() >= kGroupedFromTiles && plan.samples <= 1 && !(gmemOff_ & kGmemInlineState) && options.dedupRegs);
    // (for every draw of such a pass or none: one whose static state went into the groups by register would leave its
    // values there, set again over the static group's by the next draw that rebuilt those groups -- on the phone the GPU
    // hung, 28.11, st1. A stage's private memory is in its static state: its place and layout in the key.)
    /*
     * ... and "for every draw or none" holds by the pass, not by the draw: a draw that cannot have one (a stage's device
     * buffers, an empty key) puts its static state into the groups by register, and a static group after it is then
     * overwritten by those registers as the groups are set again (each tile's start runs them after group 0) -- RenderBox
     * takes turns between such draws and others in one pass, and the weather widget's temperature and lines under it were
     * never drawn in WidgetRenderer (30.11; NoStatics brought them back). So once a draw of the pass went in by register,
     * the rest of the pass does too.
     */
    const bool staticsOk = groupedNow && !dual && !staticKey.empty() && !(joins && open_->nonStatic) &&
                           !(gmemOff_ & (kGmemGroupsOneProgram | kGmemGroupsAllDirty | kGmemNoStatics));
    if (staticsOk) {
        for (const auto& [stage, b] : {std::pair<const Stage*, const Bindings*>{&program.vs, vsb}, {&program.fs, fsb}}) {
            if (stage->k.pvtmemSize == 0) continue;
            const PrivateMemory& pm = b->privateMemory;
            const uint64_t words[3] = {pm.address, uint64_t(pm.perFiber) << 32 | pm.perSp, pm.perWave ? 1u : 0u};
            staticKey.insert(staticKey.end(), reinterpret_cast<const uint8_t*>(words), reinterpret_cast<const uint8_t*>(words) + sizeof words);
        }
    }
    int staticFound = -1;
    uint64_t staticHash = 0;
    static thread_local pm4::Stream staticWords;
    staticWords.clear();
    if (staticsOk) {
        staticHash = 0xcbf29ce484222325ull;
        for (uint8_t c : staticKey) staticHash = (staticHash ^ c) * 0x100000001b3ull;
        if (joins) {
            for (size_t k = 0; k < open_->statics.size(); k++) {
                const OpenPass::StaticGroup& e = open_->statics[k];
                if (e.hash == staticHash && e.key == staticKey) {
                    staticFound = int(k);
                    break;
                }
            }
        }
        if (staticFound >= 0) drawstats::joined.fetch_add(1, std::memory_order_relaxed);
    } else if (options.dedupRegs && joins && !open_->staticKey.empty() && open_->staticKey == staticKey) {
        drawstats::joined.fetch_add(1, std::memory_order_relaxed);
        encodeOptions.zsNone = encodeOptions.mrt = encodeOptions.msaaOff = encodeOptions.renderCntl = encodeOptions.lrzOff = false;
        encodeOptions.vpc = encodeOptions.fsInputs = encodeOptions.fsOutputs = false;
    }
    if (gmemOff_ & kGmemFetchBarrier) encodeOptions.fbReadOrdered = false;
    if (gmemOff_ & kGmemSysmemUnordered) encodeOptions.fbReadOrderedSysmem = false;
    if (gmem && (gmemOff_ & (kGmemFetchNoBarrier | kGmemOrderAll))) encodeOptions.fbReadBarrier = false;
    if (gmem && (gmemOff_ & kGmemOrderAll)) encodeOptions.fbReadOrderAll = true;
    if (gmem && (gmemOff_ & kGmemHeavyBarrier)) encodeOptions.fbReadBarrierLight = false;
    const bool afterFetch = joins && open_->lastFetched;
    if (gmem && (options.gmemBinning || gmemBinning_) && queue_.binningOk() && options.gmemBinningStage < 3) encodeOptions.visCullUse = true;
    clock.mark(drawprof::kBegin);
    const uint64_t drawTableGpu = table.buffer != nullptr ? table.gpuAddress() : 0;
    uint8_t* const drawTableCpu = table.buffer != nullptr ? table.contents() : nullptr;
    if (!render::encodeInPass(body, program, pass, d, *vsb, *fsb, vsProgram, fsProgram, drawTableGpu, drawTableCpu, &why, encodeOptions,
                              gmem ? &plan : nullptr, afterFetch, useGroups ? &groupSink : nullptr)) {
        gmemClears_ = 0;
        return refuseWork(why);
    }
    if (clock.last != 0) clock.last = drawprof::now();
    const bool grouped = useGroups && groupSink.grouped;
    if (drawprof::on) {
        const drawprof::Way way = !grouped ? drawprof::kWayOff : dual ? drawprof::kWayDual : gmem ? drawprof::kWayGmem : drawprof::kWayGroups;
        drawprof::ways[way]++;
        drawprof::wayWords[way] += body.size();
    }
    if (dual) {
        Piece sysTable = table;
        if (!useGroups && program.fs.fbRead && !piece(render::kTableBytes, &sysTable, &why)) {
            gmemClears_ = 0;
            return fail(std::string("no memory for the draw's table: ") + why);
        }
        render::Options sysOptions = encodeOptions;
        sysOptions.visCullUse = options.visCullUse;
        sysOptions.fbReadBarrier = options.fbReadBarrier;
        sysOptions.fbReadOrderAll = false;
        sysOptions.fbReadBarrierLight = options.fbReadBarrierLight;
        groupSink.tableFrom = (sysTable.buffer != nullptr && table.buffer != nullptr && sysTable.gpuAddress() == table.gpuAddress()) ? groupSink.tableEnd : 0;
        if (useGroups) groupSink.passState = joins ? open_->sysDrawState.get() : sysDraw0State_.get();
        drawprof::inDual = true;
        const bool encoded = render::encodeInPass(bodySys, program, pass, d, *vsb, *fsb, vsProgram, fsProgram,
                                                  sysTable.buffer != nullptr ? sysTable.gpuAddress() : 0,
                                                  sysTable.buffer != nullptr ? sysTable.contents() : nullptr,
                                                  &why, sysOptions, nullptr, joins && open_->lastFetched, useGroups ? &groupSink : nullptr);
        drawprof::inDual = false;
        if (!encoded) {
            gmemClears_ = 0;
            return refuseWork(why);
        }
    }
    clock.mark(drawprof::kDual);
    auto stageBufWrites = [&](const Kernel& k, uint8_t stageBit, size_t slot) -> bool {
        return (program.ssboWrites & stageBit) != 0 && slot < k.numSsbos && !(slot < 32 && ((k.ssboUndeclared >> slot) & 1));
    };
    const bool useCheap = joins ? open_->cheap : cheap;
    bool drawWrotePass = false;
    uint32_t preFlush = 0;
    if (useCheap) {
        if (!joins) {
            if (pass.color0 != nullptr) preFlush |= hazardColorAttachment(*pass.color0, pass.level, pass.slice, gmem && !dual);
            for (const ColorAttachment& a : pass.more) {
                if (a.texture != nullptr) preFlush |= hazardColorAttachment(*a.texture, a.level, a.slice, gmem && !dual);
            }
            if (pass.depth != nullptr) preFlush |= hazardDepthAttachment(*pass.depth);
            if (pass.stencil != nullptr && pass.stencil != pass.depth) preFlush |= hazardDepthAttachment(*pass.stencil);
        }
        auto checkReadBo = [&](const Bo* bo) {
            if (joins && open_->seenPassReads.contains(bo)) return;
            preFlush |= hazardReadUche(bo);
        };
        for (const auto& [b, k, bit] : {std::tuple<const Bindings*, const Kernel*, uint8_t>{vsb, &program.vs.k, 1},
                                        {fsb, &program.fs.k, 2}}) {
            for (size_t i = 0; i < b->buffers.size(); i++) {
                const Binding& x = b->buffers[i];
                if (x.buffer == nullptr) continue;
                if (stageBufWrites(*k, bit, i)) {
                    preFlush |= hazardWriteUche(&x.buffer->bo());
                    drawWrotePass = true;
                } else {
                    checkReadBo(&x.buffer->bo());
                }
            }
            for (size_t i = 0; i < b->textures.size(); i++) {
                const Texture* t = b->textures[i];
                if (t == nullptr) continue;
                if (i < kMaxTextureSlots && k->textures[i].fbTarget != 0) continue;
                const bool writes = i < kMaxTextureSlots && k->textures[i].kind == kTexImage && k->textures[i].write;
                if (writes) {
                    preFlush |= hazardWriteUche(&t->buffer()->bo());
                    drawWrotePass = true;
                } else {
                    checkReadBo(&t->buffer()->bo());
                }
            }
        }
        if (d.indexBuffer != nullptr) checkReadBo(&d.indexBuffer->bo());
        if (d.indirect != nullptr) {
            if (!(joins && open_->seenPassReads.contains(&d.indirect->bo()))) {
                preFlush |= hazardReadCp(&d.indirect->bo());
            }
        }
        if (d.visibilityMode != 0 && d.visibility != nullptr) {
            preFlush |= hazardWriteUche(&d.visibility->bo());
            drawWrotePass = true;
        }
        if (!emitFlush(preFlush, &why)) {
            gmemClears_ = 0;
            return fail(why);
        }
    }
    if (!joins) {
        {
            const Texture* first = pass.color0 != nullptr ? pass.color0 : pass.depth;
            const size_t stamped = profiled_.size();
            stampStart(kPassDraw, first ? first->width() : 0, first ? first->height() : 0);
            if (profiled_.size() > stamped) {
                profiled_.back().tuneKey = tuneKey;
                if (!gmem) {
                    profiled_.back().sysmemWhy = !(options.gmem && gmem_) ? std::string("GMEM off (metal_gmem=1 turns it on)")
                                                 : tunedChoice            ? std::string("the queue measured such passes cheaper in sysmem")
                                                 : gmemWhy_.empty()       ? std::string("not said")
                                                                          : gmemWhy_;
                }
            }
        }
        open_ = takePass();
        for (pm4::Stream* s : {&open_->bodies, &open_->sysStream, &open_->headGmem}) {
            if (s->chipId() != chip) *s = pm4::Stream(chip);
        }
        open_->pass = pass;
        open_->options = options;
        open_->table = passTable.gpuAddress();
        // (what was undefined as the pass opened, before its own writes make it defined: a Load of it loads nothing)
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            const Texture* t = i == 0 ? pass.color0 : pass.more[i - 1].texture;
            if (t != nullptr && t->buffer()->discarded() && !(gmemOff_ & kGmemLoadUndefined)) open_->undefined |= 1u << i;
        }
        {
            uint32_t ac = 0;
            for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
                const Texture* t = i == 0 ? pass.color0 : pass.more[i - 1].texture;
                if (t != nullptr) open_->passAttachBufs[ac++] = t->buffer().get();
            }
            open_->passAttachCount = ac;
        }
        if (useGroups) {
            std::swap(open_->drawState, draw0State_);
            if (dual) std::swap(open_->sysDrawState, sysDraw0State_);
        }
        if (dual) {
            appendDeduped(open_->sysStream, drawHeadSys_, open_->regs);
            open_->headGmem.clear();
            appendStream(open_->headGmem, drawHead_);
        } else if (options.dedupRegs) {
            appendDeduped(stream_, drawHead_, open_->regs);
        } else {
            appendStream(stream_, drawHead_);
        }
        open_->dual = dual;
        open_->gmem = gmem;
        open_->reopened = reopened;
        open_->cheap = cheap;
        open_->plan = plan;
        open_->clears = gmemClears_;
        memcpy(open_->clearWords, gmemClearWords_, sizeof open_->clearWords);
        gmemClears_ = 0;
        open_->kind = kind;
        open_->ordinal = ordinal;
        open_->promoted = promoted;
        // (draw-state groups for a pass of several tiles: a tile or two reads every draw anyway, and the groups cost the
        // processor here what the deduplication does. Not a multisample one: Maps' 4x pass draws layers that reach
        // nearly every tile, so few draws are skipped, and a drawn draw's whole groups cost the tiles more than the
        // inline words' differences -- 11.90 ms a frame with groups against 11.51 inline, where the window server's
        // passes took 8.87 against 10.07 (mapsab5, metal_gmem_cycle, 26.11))
        open_->grouped = gmem && plan.tiles() >= kGroupedFromTiles && plan.samples <= 1 && !(gmemOff_ & kGmemInlineState) && options.dedupRegs;
        useAttachments(pass);
        counts_.passes++;
    }
    clock.mark(drawprof::kBegin);
    if (open_->gmem) {
        uint32_t a[4];
        if (render::drawArea(pass, d, a)) {
            open_->area[0] = std::min(open_->area[0], a[0]);
            open_->area[1] = std::min(open_->area[1], a[1]);
            open_->area[2] = std::max(open_->area[2], a[2]);
            open_->area[3] = std::max(open_->area[3], a[3]);
        }
        open_->written |= render::drawnAttachments(program, pass);
        if (si != nullptr) {
            open_->read |= si->fbReadMask;
        } else {
            for (uint32_t i = 0; i < kMaxDrawTextureSlots && i < program.fs.k.numTextureSlots; i++) {
                if (program.fs.k.textures[i].fbTarget != 0) open_->read |= 1u << (program.fs.k.textures[i].fbTarget - 1u);
            }
        }
    }
    open_->lastFetched = program.fs.fbRead != 0;
    open_->grouped = grouped;
    open_->fetches += program.fs.fbRead != 0 ? 1 : 0;
    open_->draws++;
    nameProfiled(program.name, uintptr_t(pass.color0 != nullptr ? pass.color0 : pass.depth));
    pm4::Stream& into = open_->gmem ? open_->bodies : stream_;
    const bool listed = profileDraws_ && drawsProfiled_.size() < kMaxProfiledDraws;
    const bool timed = listed && !open_->gmem;
    if (listed) {
        DrawTime dt{program.name != nullptr ? program.name : "?", 0};
        dt.name += " fs:" + std::to_string(program.fs.k.numWords) + "w v:" + std::to_string(d.vertexCount) + (program.blend.enabled ? " blend" : "");
        for (size_t i = 0; i < fsBindings.textures.size(); i++) {
            const Texture* t = fsBindings.textures[i];
            if (t == nullptr || ((fsBindings.nullMask >> i) & 1)) continue;
            dt.name += " " + std::to_string(i) + ":" + std::to_string(t->width()) + "x" + std::to_string(t->height()) + "/" + t->info().name +
                       (t->levels() > 1 ? "/" + std::to_string(t->levels()) + "levels" : std::string());
        }
        for (size_t i = 0; i < fsBindings.samplers.size(); i++) {
            const Sampler* sm = fsBindings.samplers[i];
            if (sm == nullptr) continue;
            char w[40];
            snprintf(w, sizeof w, " s%zu:%x", i, sm->words[0]);
            dt.name += w;
        }
        dt.pass = profiled_.empty() ? 0 : uint32_t(profiled_.size() - 1);
        render::drawArea(pass, d, dt.area);
        if (timed) dt.slot = int32_t(timedDraws_++);
        drawsProfiled_.push_back(dt);
        if (timed) drawStamp(uint32_t(2 * dt.slot));
    }
    if (open_->gmem && open_->grouped) {
        if (!staticsOk) open_->nonStatic = true;
        const StaticUse su{staticFound, &staticWords, &staticKey, staticHash};
        bool forgot = appendGrouped(into, body, staticsOk ? &su : nullptr);
        if (open_->dual) forgot = appendDeduped(open_->sysStream, bodySys, open_->regs) || forgot;
        if (forgot) staticKey.clear();
        std::swap(open_->staticKey, staticKey);
        keySpare = std::move(staticKey);
    } else if (options.dedupRegs && open_->options.dedupRegs) {
        bool forgot = appendDeduped(into, body, open_->gmem ? open_->bodyRegs : open_->regs);
        if (open_->dual) forgot = appendDeduped(open_->sysStream, bodySys, open_->regs) || forgot;
        if (forgot) staticKey.clear();
        std::swap(open_->staticKey, staticKey);
        keySpare = std::move(staticKey);
    } else {
        appendStream(into, body);
        if (open_->dual) appendStream(open_->sysStream, bodySys);
    }
    if (timed) drawStamp(uint32_t(2 * (timedDraws_ - 1) + 1));
    clock.mark(drawprof::kAppend);
    counts_.draws++;
    if (needStamps() && !profiled_.empty()) profiled_.back().draws++;
    const bool trackCheap = open_->cheap;
    if (trackCheap && drawWrotePass) open_->seenPassReads.clear();
    const bool deferReads = trackCheap && (open_->gmem || open_->dual);
    auto isPassAttach = [&](const Bo* bo) {
        if (open_->passAttachCount == 1) return &open_->passAttachBufs[0]->bo() == bo;
        for (uint32_t i = 0; i < open_->passAttachCount; i++) {
            if (&open_->passAttachBufs[i]->bo() == bo) return true;
        }
        return false;
    };
    auto pushRead = [&](const Bo* bo) {
        if (bo == nullptr) return;
        if (!isPassAttach(bo)) {
            if (!open_->seenPassReads.add(bo, 0)) return;
        }
        if (deferReads) open_->readBos.push_back(bo);
        else noteRead(bo);
    };
    if (trackCheap && !deferReads) {
        if (!joins || preFlush != 0) {
            if (pass.color0 != nullptr) markCcuColorWrite(*pass.color0, pass.level, pass.slice);
            for (const ColorAttachment& a : pass.more) {
                if (a.texture != nullptr) markCcuColorWrite(*a.texture, a.level, a.slice);
            }
            if (pass.depth != nullptr) {
                markCcuDepthWrite(&pass.depth->buffer()->bo());
                drawsNeedEndDepth_ = true;
            }
            if (pass.stencil != nullptr && pass.stencil != pass.depth) {
                markCcuDepthWrite(&pass.stencil->buffer()->bo());
                drawsNeedEndDepth_ = true;
            }
        }
        drawsNeedEndCcu_ = true;
        workNeedsEndCache_ = true;
    }
    for (const auto& [b, k, bit] : {std::tuple<const Bindings*, const Kernel*, uint8_t>{vsb, &program.vs.k, 1},
                                    {fsb, &program.fs.k, 2}}) {
        const bool stageHasSsbos = k->numSsbos != 0;
        for (size_t i = 0; i < b->buffers.size(); i++) {
            const Binding& x = b->buffers[i];
            if (x.buffer == nullptr) continue;
            useOnce(*x.buffer, stageHasSsbos);
            if (trackCheap) {
                if (stageBufWrites(*k, bit, i)) markUcheWrite(&x.buffer->bo());
                else pushRead(&x.buffer->bo());
            }
        }
        for (size_t i = 0; i < b->textures.size(); i++) {
            const Texture* t = b->textures[i];
            if (t == nullptr) continue;
            const bool writes = i < kMaxTextureSlots && k->textures[i].kind == kTexImage && k->textures[i].write;
            useOnce(*t->buffer(), writes);
            keepOnce(t->buffer());
            if (trackCheap && !(i < kMaxTextureSlots && k->textures[i].fbTarget != 0)) {
                if (writes) markUcheWrite(&t->buffer()->bo());
                else pushRead(&t->buffer()->bo());
            }
        }
    }
    if (d.indexBuffer != nullptr) {
        useOnce(*d.indexBuffer, false);
        if (trackCheap) pushRead(&d.indexBuffer->bo());
    }
    if (d.indirect != nullptr) {
        useOnce(*d.indirect, false);
        if (trackCheap) pushRead(&d.indirect->bo());
    }
    if (d.visibilityMode != 0 && d.visibility != nullptr) {
        useOnce(*d.visibility, true);
        if (trackCheap) markSysmemWrite(&d.visibility->bo(), true);
    }
    clock.mark(drawprof::kUses);
    if (clock.last != 0) drawprof::draws++;
    return true;
}

bool CommandBuffer::blit(const Texture& src, uint32_t srcLevel, render::BlitRect s, const Texture& dst, uint32_t dstLevel, render::BlitRect d, bool linear,
                         const render::Options& options) {
    // A compressed texture's rows are its truth (Texture::staging): a copy reads them and writes them, and a draw that
    // samples it after one wrote copies them into the compressed layout first (freshen)
    if (src.staging() != nullptr || dst.staging() != nullptr) {
        const bool ok = blitInto(src.staging() != nullptr ? *src.staging() : src, srcLevel, s, dst.staging() != nullptr ? *dst.staging() : dst, dstLevel, d,
                                 linear, options);
        if (ok && dst.staging() != nullptr) dst.markStale();
        return ok;
    }
    return blitInto(src, srcLevel, s, dst, dstLevel, d, linear, options);
}

// the textures' compressed copies in, for a draw or a dispatch about to sample them (Texture::staging): each one whose
// rows changed since the last copy, by the 2D engine, in a pass of its own before the work's
bool CommandBuffer::freshen(const Bindings& b, const render::Options& options) {
    for (const Texture* t : b.textures) {
        if (t == nullptr || t->staging() == nullptr || !t->takeStale()) continue;
        const render::BlitRect all{0, 0, t->width(), t->height()};
        if (!blitInto(*t->staging(), 0, all, *t, 0, all, false, options)) {
            t->markStale();
            return false;
        }
    }
    return true;
}

bool CommandBuffer::blitInto(const Texture& src, uint32_t srcLevel, render::BlitRect s, const Texture& dst, uint32_t dstLevel, render::BlitRect d, bool linear,
                             const render::Options& options) {
    if (status_ > kEnqueued) {
        return fail("blit after commit");
    }
    closePass();   // the copy reads what the draws before it wrote: their pass's tail first
    std::string why;
    // A copy of a level onto itself. Metal leaves it to the GPU, and an Apple GPU does it -- VectorKit (MapKit's snapshot
    // service) copies its glyph textures onto themselves, in place and shifted by part of their width. The rectangle onto
    // itself is nothing to do; overlapping ones go through a texture of their own, so the result is that of a memmove.
    if (&src == &dst && srcLevel == dstLevel && s.x < d.x + d.w && d.x < s.x + s.w && s.y < d.y + d.h && d.y < s.y + s.h) {
        const TextureLevel L = src.level(srcLevel);
        if (uint64_t(s.x) + s.w > L.width || uint64_t(s.y) + s.h > L.height || uint64_t(d.x) + d.w > L.width || uint64_t(d.y) + d.h > L.height) {
            return fail("a copy within one level whose rectangles fall outside it");
        }
        if (s.x == d.x && s.y == d.y && s.w == d.w && s.h == d.h) {
            return true;
        }
        TextureDesc between;
        between.format = src.format();
        between.width = s.w;
        between.height = s.h;
        std::shared_ptr<Texture> t = Texture::make(queue_.gpu(), between, &why);
        if (t == nullptr) {
            return fail("no texture to copy an overlapping rectangle through: " + why);
        }
        keep(t->buffer());
        return blit(src, srcLevel, s, *t, 0, render::BlitRect{0, 0, s.w, s.h}, false, options) &&
               blit(*t, 0, render::BlitRect{0, 0, s.w, s.h}, dst, dstLevel, d, linear, options);
    }
    Piece table;
    if (!piece(render::kTableBytes, &table, &why)) {
        return fail(std::string("no memory for the copy's table: ") + why);
    }
    const bool cheap = cheapBreaks() && options.batchStart && options.ccuCntl && !options.tailTimestampBit &&
                       options.tailCcuFlush && options.tailDepthFlush && options.tailCacheFlush && !options.tailRbDone;
    if (cheap && !ensureHwInit(&why)) {
        return fail(why);
    }
    render::Options eff = options;
    if (cheap) {
        eff.batchStart = false;
        eff.ccuCntl = false;
    }
    pm4::Stream added(stream_.chipId());   // (the chip this buffer was made for: asked again, a stopped GPU answers 0)
    if (!render::encodeBlit(added, src, srcLevel, s, dst, dstLevel, d, linear, table.gpuAddress(), table.contents(), &why, eff, cheap)) {
        return refuseWork(why);
    }
    if (cheap) {
        uint32_t flags = hazardReadUche(&src.buffer()->bo()) | hazardWriteUche(&dst.buffer()->bo());
        const auto it = hazards_.find(&dst.buffer()->bo());
        if (it != hazards_.end()) {
            if (it->second.dirty & kDirtyCcuColor) flags |= kFlushCcuColor | kFlushWfi;
            if (it->second.dirty & kDirtyCcuDepth) flags |= kFlushCcuDepth | kFlushWfi;
        }
        if (!emitFlush(flags, &why)) return fail(why);
    }
    counts_.copies++;
    stampStart(kPassCopy, d.w, d.h);
    appendStream(stream_, added);
    stampEnd();
    use(*src.buffer(), false);
    use(*dst.buffer(), true);
    keep(src.buffer());
    keep(dst.buffer());
    if (cheap) {
        noteRead(&src.buffer()->bo());
        markSysmemWrite(&dst.buffer()->bo(), false);
        drawnTargets_.insert(&dst.buffer()->bo());
        drawsNeedEndCcu_ = true;
        workNeedsEndCache_ = true;
    }
    return true;
}

bool CommandBuffer::generateMipmaps(const Texture& t, const render::Options& options) {
    // an array's or a cube's levels are every layer's: level by level, slice by slice, each (level, slice) the one-level
    // 2D view of it -- the blit addresses a level of slice 0 only
    const bool layered = t.type() == TextureType::k2DArray || t.type() == TextureType::kCube || t.type() == TextureType::kCubeArray;
    if (layered && t.depth() > 1 && t.levels() > 1) {
        std::shared_ptr<Texture> self = Texture::byResourceId(t.resourceId());
        if (self == nullptr) return fail("generateMipmaps of a texture the registry does not know");
        for (uint32_t z = 0; z < t.depth(); z++) {
            for (uint32_t l = 1; l < t.levels(); l++) {
                std::string why;
                std::shared_ptr<Texture> a = Texture::view(self, t.format(), TextureType::k2D, l - 1, 1, z, 1, &why);
                std::shared_ptr<Texture> b = a != nullptr ? Texture::view(self, t.format(), TextureType::k2D, l, 1, z, 1, &why) : nullptr;
                if (b == nullptr) return fail("generateMipmaps of slice " + std::to_string(z) + ": " + why);
                keepAlive(a);
                keepAlive(b);
                if (!blit(*a, 0, render::BlitRect{0, 0, a->width(), a->height()}, *b, 0, render::BlitRect{0, 0, b->width(), b->height()}, true, options)) {
                    return false;
                }
            }
        }
        return true;
    }
    for (uint32_t l = 1; l < t.levels(); l++) {
        const TextureLevel a = t.level(l - 1), b = t.level(l);
        if (!blit(t, l - 1, render::BlitRect{0, 0, a.width, a.height}, t, l, render::BlitRect{0, 0, b.width, b.height}, true, options)) {
            return false;
        }
    }
    return true;
}

// every attachment of a pass, used for writing and kept until completion
void CommandBuffer::useAttachments(const RenderPass& pass) {
    for (const Texture* t : {pass.color0, pass.depth}) {
        if (t == nullptr) continue;
        useOnce(*t->buffer(), true);
        keepOnce(t->buffer());
    }
    for (const ColorAttachment& a : pass.more) {
        if (a.texture == nullptr) continue;
        useOnce(*a.texture->buffer(), true);
        keepOnce(a.texture->buffer());
    }
}

// the open pass's tail: what puts its colour and depth in memory, before anything else is recorded or the buffer runs
bool CommandBuffer::append(CommandBuffer& other) {
    if (status_ > kEnqueued || other.status_ > kEnqueued) {
        return fail("append after commit");
    }
    if (!other.error_.empty()) {
        return fail(other.error_);
    }
    closePass();         // each pass ends in its own stream: nothing of this one's continues into the other's
    other.closePass();
    if (cheapBreaks() && other.hwInited_) {
        std::string why;
        if (!flushAllDirty(&why)) return fail(why);
    }
    appendStream(stream_, other.stream_);
    other.stream_ = pm4::Stream{};
    if (cheapBreaks()) {
        for (const auto& kv : other.hazards_) {
            BoHazard& dst = hazards_[kv.first];
            dst.dirty |= kv.second.dirty;
            if (kv.second.dirty & kDirtyCcuColor) {
                dst.ccuBase = kv.second.ccuBase;
                dst.ccuPitch = kv.second.ccuPitch;
                dst.ccuFormat = kv.second.ccuFormat;
            }
        }
        for (const Bo* bo : other.readSinceWfi_) readSinceWfi_.insert(bo);
        for (const Bo* bo : other.drawnTargets_) drawnTargets_.insert(bo);
        ccuColorDirty_ |= other.ccuColorDirty_;
        ccuDepthDirty_ |= other.ccuDepthDirty_;
        ucheDirty_ |= other.ucheDirty_;
        drawsNeedEndCcu_ |= other.drawsNeedEndCcu_;
        drawsNeedEndDepth_ |= other.drawsNeedEndDepth_;
        workNeedsEndCache_ |= other.workNeedsEndCache_;
        hwInited_ |= other.hwInited_;
        other.hazards_.clear();
        other.readSinceWfi_.clear();
        other.drawnTargets_.clear();
        other.ccuColorDirty_ = other.ccuDepthDirty_ = other.ucheDirty_ = false;
        other.drawsNeedEndCcu_ = other.drawsNeedEndDepth_ = other.workNeedsEndCache_ = false;
        other.hwInited_ = false;
    }
    uses_.insert(uses_.end(), other.uses_.begin(), other.uses_.end());
    kept_.insert(kept_.end(), other.kept_.begin(), other.kept_.end());
    keptAny_.insert(keptAny_.end(), other.keptAny_.begin(), other.keptAny_.end());
    other.uses_.clear();
    other.kept_.clear();
    other.groupsKept_ = nullptr;
    other.keptAny_.clear();
    other.seen_.clear();      // (what it saw is this one's now, kept and named here; seen again, it is kept once more)
    other.seenUses_.clear();
    counts_.passes += other.counts_.passes;
    counts_.draws += other.counts_.draws;
    counts_.dispatches += other.counts_.dispatches;
    counts_.copies += other.counts_.copies;
    counts_.clears += other.counts_.clears;
    counts_.gmemPasses += other.counts_.gmemPasses;
    counts_.binnedPasses += other.counts_.binnedPasses;
    counts_.tiles += other.counts_.tiles;
    other.counts_ = Counts{};
    return true;
}

void CommandBuffer::closePass() {
    if (open_ == nullptr) {
        return;
    }
    const uint32_t weight = gmemWeight(open_->draws, open_->fetches, open_->reopened);
    if (open_->kind != 0) queue_.noteDraws(open_->kind, open_->ordinal, weight);
    // what it touched, for its like's GMEM next time (gmemPlan's LIKELY): known of a pass drawn for tiles, either way
    if (open_->kind != 0 && open_->gmem) queue_.noteTouched(open_->kind, open_->ordinal, open_->written | open_->read | open_->clears | open_->missed);
    if (open_->dual) {
        // recorded both ways: tiles for a pass of enough draws (gmemWeight), else the sysmem words, head and all
        if (weight >= gmemMinDraws_ || open_->plan.samples > 1 || open_->promoted) {
            appendStream(stream_, open_->headGmem);
        } else {
            appendStream(stream_, open_->sysStream);
            open_->gmem = false;
            if (needStamps() && !profiled_.empty()) {
                profiled_.back().sysmemWhy = std::to_string(open_->draws) + " draws" +
                                             (open_->fetches ? " (" + std::to_string(open_->fetches) + " fetching, weighing " + std::to_string(weight) + ")" : "") +
                                             ", fewer than metal_gmem_draws=" + std::to_string(gmemMinDraws_);
            }
        }
        open_->dual = false;
    }
    if (open_->gmem && open_->bodies.size() != 0) {
        Piece ib;
        std::string why;
        const std::vector<uint32_t>& w = open_->bodies.words();
        if (!piece(4 * w.size(), &ib, &why)) {
            // (the draws were encoded for tiles: they cannot run in sysmem instead)
            retirePass();
            fail(std::string("no memory for a GMEM pass's draws: ") + why);
            return;
        }
        std::memcpy(ib.contents(), w.data(), 4 * w.size());
        // The tiles over the render area alone, and of the attachments only those the draws touch: one they neither
        // write nor read keeps its memory as it is. A touched one is loaded unless its load action is DontCare and the
        // area's granules stay above its last row (below it the store would put back what it never loaded into the
        // rows of the next layer or level; CoreAnimation's second screen, DontCare, is 2436 rows, a multiple of 4).
        render::GmemPlan plan = open_->plan;
        const auto [W, H] = render::windowOf(open_->pass);
        // (a Clear in the tiles clears what they cover: a pass that clears so is tiled over the whole window, as the
        // fill it stands in for covers it -- over the draws' area alone the rest kept its old pixels, probe "a Clear in
        // the tiles": 1224468 of them)
        // (and of GMEM only the attachments the tiles touch take a share: CoreAnimation's passes after its main one keep
        // the RGBA16Float screen and the path mask attached and draw into the first screen alone, in 56 bins where 14 do)
        // (a multisample attachment with a resolveTexture is resolved whether the draws touched it or not: it has a bin)
        uint32_t resolving = 0;
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            const Texture* t = i == 0 ? open_->pass.color0 : open_->pass.more[i - 1].texture;
            const Texture* r = i == 0 ? open_->pass.resolve : open_->pass.more[i - 1].resolve;
            if (t != nullptr && r != nullptr) resolving |= 1u << i;
        }
        const uint32_t touched = (gmemOff_ & kGmemEveryAttachment) ? ~0u : (open_->written | open_->read | open_->clears | resolving);
        const bool shared = !(gmemOff_ & kGmemNoShare) && render::gmemShare(&plan, touched);
        if (open_->area[0] <= open_->area[2] && open_->area[1] <= open_->area[3] && !(gmemOff_ & kGmemWholeArea) && open_->clears == 0) {
            render::gmemTiles(&plan, open_->area);
        } else if (shared) {
            const uint32_t whole[4] = {0, 0, W - 1, H - 1};
            render::gmemTiles(&plan, whole);
        }
        // (past the right edge the granules land in the row's own padding, which gmemPlan saw the pitch hold; only the
        // rows past the bottom may be another layer's or level's)
        const bool inside = render::alignUp(plan.area[3] + 1, a6xx::kGmemAlignH) <= H;
        uint32_t load = 0, store = 0;
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            const Texture* t = i == 0 ? open_->pass.color0 : open_->pass.more[i - 1].texture;
            const bool every = (gmemOff_ & kGmemEveryAttachment) != 0;
            const bool cleared = (open_->clears >> i) & 1;   // (cleared in the tiles: stored though no draw wrote it)
            if (t == nullptr || (!every && !cleared && (((open_->written | open_->read | resolving) >> i) & 1) == 0)) continue;
            const LoadAction la = i == 0 ? open_->pass.load : open_->pass.more[i - 1].load;
            const StoreAction sa = i == 0 ? open_->pass.store : open_->pass.more[i - 1].store;
            // (a Load of undefined memory loads nothing, as DontCare: Buffer::discarded)
            const bool undefinedLoad = la == LoadAction::kLoad && ((open_->undefined >> i) & 1) != 0;
            if (!cleared && (every || !((la == LoadAction::kDontCare || undefinedLoad) && inside))) load |= 1u << i;
            if ((every || cleared || ((open_->written >> i) & 1)) && (sa != StoreAction::kDontCare || open_->goesOn)) store |= 1u << i;
        }
        // Binned only with the grid's corner at the window's: the hardware bins the binning pass's primitives on a grid from
        // the window's corner, and a pass tiled over its render area alone (gmemTiles: the corner at the area's, aligned
        // down) would give each tile the visibility of a bin somewhere else on the screen -- on the phone the low-battery
        // alert left out of most frames while a finger moved on it. Such a pass draws every draw in its few tiles: its
        // draws' USE_VISIBILITY is ignored under CP_SET_VISIBILITY_OVERRIDE 1.
        uint64_t vsc = 0;
        if ((open_->options.gmemBinning || gmemBinning_) && queue_.binningOk() && plan.x0 == 0 && plan.y0 == 0) {
            std::shared_ptr<Buffer> v = queue_.vscBuffer(&why);
            if (v == nullptr) {
                retirePass();
                fail(std::string("no memory for the visibility streams: ") + why);
                return;
            }
            use(*v, true);
            keep(v);
            vsc = v->gpuAddress();
        }
        pm4::Stream tiles(stream_.chipId());
        render::Options tileOptions = open_->options;
        if (gmemOff_ & kGmemUncondLoadStore) tileOptions.gmemCondLoadStore = false;
        if (gmemOff_ & kGmemUncondDraws) tileOptions.gmemCondDraws = false;
        // (the draws as IB2s of whole packets that IB_SIZE's 20 bits can count: a pass of some thousands of draws is more
        // than 2^20 words, which one IB2 ran modulo 2^20)
        std::vector<std::pair<uint64_t, uint32_t>> bodies;
        for (const auto& [first, words] : pm4::ibRuns(w)) bodies.emplace_back(ib.gpuAddress() + 4ull * first, words);
        const bool cleanColor = open_->cheap ? ccuColorDirty_ : true;
        const bool cleanDepth = open_->cheap ? ccuDepthDirty_ : true;
        render::encodeGmem(tiles, open_->pass, plan, bodies, open_->table, tileOptions, load, store, open_->read != 0,
                           open_->clears, open_->clearWords, vsc, cleanColor, cleanDepth, open_->cheap, resolving);
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            const Texture* r = i == 0 ? open_->pass.resolve : open_->pass.more[i - 1].resolve;
            if ((resolving >> i) & 1) {
                use(*r->buffer(), true);
                keep(r->buffer());
            }
        }
        appendStream(stream_, tiles);
        // the GPU-only attachments the tiles touched and did not store: undefined now (Buffer::discarded)
        for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
            const Texture* t = i == 0 ? open_->pass.color0 : open_->pass.more[i - 1].texture;
            if (t != nullptr && (((open_->written | open_->read | open_->clears | resolving) >> i) & 1) != 0 && ((store >> i) & 1) == 0) t->buffer()->setDiscarded(true);
        }
        counts_.gmemPasses++;
        if (vsc != 0) counts_.binnedPasses++;
        counts_.tiles += plan.tiles();
        if (needStamps() && !profiled_.empty()) {
            profiled_.back().tiles = plan.tiles();
            uint8_t attached = 0;
            for (uint32_t i = 0; i < kMaxColorOutputs; i++) attached |= (i == 0 ? open_->pass.color0 : open_->pass.more[i - 1].texture) != nullptr ? 1u << i : 0u;
            profiled_.back().attached = attached;
            profiled_.back().touched = uint8_t(open_->written | open_->read);
        }
        if (open_->cheap) {
            if (cleanColor) {
                for (auto& kv : hazards_) kv.second.dirty &= uint8_t(~kDirtyCcuColor);
                ccuColorDirty_ = false;
                drawsNeedEndCcu_ = false;
            }
            if (cleanDepth) {
                for (auto& kv : hazards_) kv.second.dirty &= uint8_t(~kDirtyCcuDepth);
                ccuDepthDirty_ = false;
                drawsNeedEndDepth_ = false;
            }
            for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
                if (!((store >> i) & 1)) continue;
                const Texture* t = i == 0 ? open_->pass.color0 : open_->pass.more[i - 1].texture;
                if (t == nullptr) continue;
                markSysmemWrite(&t->buffer()->bo(), !stream_.gen7());
                drawnTargets_.insert(&t->buffer()->bo());
            }
            for (const Bo* bo : open_->readBos) noteRead(bo);
            drawsNeedEndCcu_ = true;
            workNeedsEndCache_ = true;
        }
    } else if (open_->cheap) {
        if (open_->pass.color0 != nullptr) markCcuColorWrite(*open_->pass.color0, open_->pass.level, open_->pass.slice);
        for (const ColorAttachment& a : open_->pass.more) {
            if (a.texture != nullptr) markCcuColorWrite(*a.texture, a.level, a.slice);
        }
        if (open_->pass.depth != nullptr) {
            markCcuDepthWrite(&open_->pass.depth->buffer()->bo());
            drawsNeedEndDepth_ = true;
        }
        if (open_->pass.stencil != nullptr && open_->pass.stencil != open_->pass.depth) {
            markCcuDepthWrite(&open_->pass.stencil->buffer()->bo());
            drawsNeedEndDepth_ = true;
        }
        for (const Bo* bo : open_->readBos) noteRead(bo);
        drawsNeedEndCcu_ = true;
        workNeedsEndCache_ = true;
    }
    if (!open_->cheap) {
        pm4::Stream tail(stream_.chipId());
        render::encodeEnd(tail, open_->pass, open_->table, open_->options);
        appendStream(stream_, tail);
    }
    stampEnd();
    // A pass drawn in sysmem has its samples in memory: its resolves are the 2D engine's, after it (as the plug-in's
    // copy at -endEncoding was), each pixel's samples averaged into the resolveTexture
    const bool tiled = open_->gmem;
    const RenderPass done = open_->pass;
    retirePass();
    for (uint32_t i = 0; !tiled && i < kMaxColorOutputs; i++) {
        const render::Attachment a = render::attachmentOf(done, i);
        if (a.texture == nullptr || a.resolve == nullptr) continue;
        const uint32_t w = a.texture->level(a.level).width, h = a.texture->level(a.level).height;
        if (!blit(*a.texture, a.level, render::BlitRect{0, 0, w, h}, *a.resolve, a.resolveLevel, render::BlitRect{0, 0, w, h}, false)) return;
    }
}

/*
 * Passes' records kept between command buffers, with the memory of their streams, shadows and draw-state groups.
 * CoreAnimation makes a command buffer a frame: each frame's first pass was a new record whose streams grew from
 * nothing -- every doubling a copy, every large free a madvise --, and every pass's groups were freed and grown again:
 * the growing and copying were a fifth of backboardd's draw calls while Control Center opened (metal_fps=sample, smp2,
 * 28.11). Any thread's (a command buffer may be destroyed on the one its completion came on), a few at most. The
 * record's type is private to CommandBuffer: kept here as an address and the function that deletes it (command.cpp's
 * ~CommandBuffer gives its last one back).
 */
namespace sparepass {
namespace {
struct Kept {
    std::mutex lock;
    std::vector<std::pair<void*, void (*)(void*)>> kept;
};
Kept& kept() {
    static Kept* k = new Kept;   // (never destroyed: a thread may give one back as the process exits)
    return *k;
}
constexpr size_t kMost = 4;
}  // namespace

void* take() {
    Kept& k = kept();
    std::lock_guard<std::mutex> g(k.lock);
    if (k.kept.empty()) return nullptr;
    void* p = k.kept.back().first;
    k.kept.pop_back();
    return p;
}

void give(void* p, void (*destroy)(void*)) {
    if (p == nullptr) return;
    Kept& k = kept();
    {
        std::lock_guard<std::mutex> g(k.lock);
        if (k.kept.size() < kMost) {
            k.kept.emplace_back(p, destroy);
            return;
        }
    }
    destroy(p);
}
}  // namespace sparepass

std::unique_ptr<CommandBuffer::OpenPass> CommandBuffer::takePass() {
    if (sparePass_ != nullptr) return std::move(sparePass_);
    if (void* p = sparepass::take()) return std::unique_ptr<OpenPass>(static_cast<OpenPass*>(p));
    return std::make_unique<OpenPass>();
}

// the closed pass's record back to what a new one is, but for the memory of its streams and shadows (takePass)
void CommandBuffer::retirePass() {
    if (open_ == nullptr) return;
    OpenPass& p = *open_;
    pm4::Stream bodies = std::move(p.bodies), sys = std::move(p.sysStream), head = std::move(p.headGmem);
    RegShadow regs = std::move(p.regs), bodyRegs = std::move(p.bodyRegs);
    std::vector<uint8_t> key = std::move(p.staticKey);
    std::vector<const Bo*> readBos = std::move(p.readBos);
    Seen seenPassReads = std::move(p.seenPassReads);
    std::unique_ptr<render::PassDrawState> drawState = std::move(p.drawState), sysDrawState = std::move(p.sysDrawState);
    p = OpenPass{};
    for (uint32_t g = 0; g < OpenPass::kDrawGroups; g++) {
        OpenPass::DrawGroup& G = groups[g];
        G.regs.clear();
        G.values.clear();
        G.last.clear();
        G.lastSeg.clear();
        G.hint = 0;
        p.groups[g] = std::move(G);
    }
    bodies.clear();
    sys.clear();
    head.clear();
    regs.clear();
    bodyRegs.clear();
    key.clear();
    readBos.clear();
    seenPassReads.clear();
    if (drawState != nullptr) drawState->reset();
    if (sysDrawState != nullptr) sysDrawState->reset();
    p.bodies = std::move(bodies);
    p.sysStream = std::move(sys);
    p.headGmem = std::move(head);
    p.regs = std::move(regs);
    p.bodyRegs = std::move(bodyRegs);
    p.staticKey = std::move(key);
    p.readBos = std::move(readBos);
    p.seenPassReads = std::move(seenPassReads);
    p.drawState = std::move(drawState);
    p.sysDrawState = std::move(sysDrawState);
    sparePass_ = std::move(open_);
}

bool CommandBuffer::clear(const RenderPass& pass, const render::Options& options) {
    if (status_ > kEnqueued) {
        return fail("clear after commit");
    }
    closePass();
    std::string why;
    const bool cheap = cheapBreaks() && options.batchStart && options.ccuCntl && !options.tailTimestampBit &&
                       options.tailCcuFlush && options.tailDepthFlush && options.tailCacheFlush && !options.tailRbDone;
    if (cheap && !ensureHwInit(&why)) {
        return fail(why);
    }
    Piece table;
    if (!piece(render::kTableBytes, &table, &why)) {
        return fail(std::string("no memory for the pass's table: ") + why);
    }
    render::Options eff = options;
    if (cheap) {
        eff.batchStart = false;
        eff.ccuCntl = false;
    }
    pm4::Stream added(stream_.chipId());   // (the chip this buffer was made for: asked again, a stopped GPU answers 0)
    if (!render::encodeClear(added, pass, table.gpuAddress(), table.contents(), &why, eff, cheap)) {
        return refuseWork(why);
    }
    if (cheap) {
        uint32_t flags = 0;
        if (pass.color0 != nullptr) flags |= hazardColorAttachment(*pass.color0, pass.level, pass.slice, false);
        for (const ColorAttachment& a : pass.more) {
            if (a.texture != nullptr) flags |= hazardColorAttachment(*a.texture, a.level, a.slice, false);
        }
        if (pass.depth != nullptr) flags |= hazardDepthAttachment(*pass.depth);
        if (pass.stencil != nullptr && pass.stencil != pass.depth) flags |= hazardDepthAttachment(*pass.stencil);
        if (!emitFlush(flags, &why)) return fail(why);
    }
    counts_.clears++;
    {
        const Texture* first = pass.color0 != nullptr ? pass.color0 : pass.depth;
        stampStart(kPassClear, first ? first->width() : 0, first ? first->height() : 0);
    }
    appendStream(stream_, added);
    stampEnd();
    useAttachments(pass);
    if (cheap) {
        auto markCleared = [&](const Texture* t, LoadAction la) {
            if (t == nullptr || la != LoadAction::kClear) return;
            markSysmemWrite(&t->buffer()->bo(), false);
            drawnTargets_.insert(&t->buffer()->bo());
        };
        markCleared(pass.color0, pass.load);
        for (const ColorAttachment& a : pass.more) markCleared(a.texture, a.load);
        if (pass.depth != nullptr && pass.depthLoad == LoadAction::kClear) {
            markSysmemWrite(&pass.depth->buffer()->bo(), false);
            drawsNeedEndDepth_ = true;
        }
        if (pass.stencil != nullptr && pass.stencilLoad == LoadAction::kClear) {
            markSysmemWrite(&pass.stencil->buffer()->bo(), false);
            drawsNeedEndDepth_ = true;
        }
        drawsNeedEndCcu_ = true;
        workNeedsEndCache_ = true;
    }
    // (a pass that only clears resolves as one that draws: its samples, the clear colour, into the resolveTexture)
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        const render::Attachment a = render::attachmentOf(pass, i);
        if (a.texture == nullptr || a.resolve == nullptr) continue;
        const uint32_t w = a.texture->level(a.level).width, h = a.texture->level(a.level).height;
        if (!blit(*a.texture, a.level, render::BlitRect{0, 0, w, h}, *a.resolve, a.resolveLevel, render::BlitRect{0, 0, w, h}, false)) return false;
    }
    return true;
}

}  // namespace hakios::metal
