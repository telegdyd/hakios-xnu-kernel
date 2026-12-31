// A GPU for the tests: the kernel driver's requests answered in this process, and the command streams run by an
// interpreter of the packets this driver writes. It is strict where the command processor is: a header whose parity
// is wrong, a count that runs past the end, an opcode it does not know, or an address outside every buffer stops the
// submission there and is counted as a fault, the way the real GPU would hang on it.
//
// What it proves and what it does not. A test that passes here has written packets that are well formed and name only
// memory the GPU was given, and a compute dispatch whose state holds together: the program preloaded from where
// SP_CS_OBJ_START points and no longer than the instruction cache (128 units hang this GPU; 127 is the limit), every
// constant load within the program's constlen, the IBO descriptors loaded from where SP_CS_IBO points, each a buffer
// view or a 2D image inside a buffer the GPU was given (a zero descriptor is a fault: an unaddressed slot gets a hole
// descriptor), the two copies of the id registers equal, the thread size the same in both places that state it, the
// grid's global size the local size times the group count, and the end-of-dispatch waits satisfiable by what the
// stream itself wrote (a wait on a word nothing writes is a hang, and is a fault here). When SP_CS_TEX_COUNT is not 0:
// the texture descriptors loaded from where SP_CS_TEX_CONST points (64-byte units, as many as the count, 64-aligned),
// at least one sampler descriptor from where SP_CS_TEX_SAMP points (16-byte units, 16-aligned), SP_CS_CONFIG's NTEX
// covering the count and equal to NSAMP (Gallium's stream, where ir3's num_samp counts images too), every non-zero
// TEX_CONST a 2D linear view of a known format whose rows lie inside a buffer and whose pitch is a multiple of
// 64 << PITCHALIGN, every TEX_SAMP with its last word 0, wrap modes the enum has, and a border clamp only with the
// border colour base registers written at a 128-aligned entry inside a buffer. What it does NOT do: run a single
// shader instruction (no ir3 interpreter: the memory a dispatch would write stays as it was), or judge the VALUE of a
// register beyond those checks. That is the phone's to prove, with arcturus-engine-probe.
//
// A draw (CP_DRAW_INDX_OFFSET) is checked the same way, against the registers written before it and the loads into the
// two stages' blocks (SB6_VS_SHADER by CP_LOAD_STATE6_GEOM, SB6_FS_SHADER by _FRAG, as tu6_stage2opcode pairs them):
// the sysmem pass begun (the RM6_DIRECT_RENDER marker, both BIN_CONTROLs BUFFERS_IN_SYSMEM with no bins); the vertex
// and fragment stages enabled in both HLSQ_xS_CNTL and SP_xS_CONFIG and the geometry stages off; each program 128-byte
// aligned, instrlen * 128 bytes inside a buffer, preloaded from exactly there by the stage's opcode with at most
// instrlen (and 127) units, every constant load within the stage's decoded CONSTLEN; the FS thread size equal in
// SP_FS_CTRL_REG0 and HLSQ_FS_CNTL_0; RB_MRT[0] a linear target of a known format whose pitch holds the window's rows and
// whose rows (counted to 4) lie inside a buffer at a 64-aligned base, SP_FS_MRT_REG[0] and GRAS_LRZ_MRT_BUF_INFO_0 the
// same format, BASE_GMEM 0; one MRT in both FS_OUTPUT_CNTL1 copies, a colour register in SP_FS_OUTPUT_REG[0], all four
// components in both RENDER_COMPONENTS copies; the blend on or off alike in RB_MRT_CONTROL[0] (both BLEND bits),
// SP_BLEND_CNTL and RB_BLEND_CNTL, a blending target's factors and opcodes ones the enums have; the FS's textures and
// samplers as a dispatch's are judged (SB6_FS_TEX, SP_FS_TEX_*), and each prefetch command a plain sample of a loaded,
// non-zero texture with a loaded sampler; no depth or stencil state without a depth
// buffer; the screen and viewport scissors inside the window scissor; viewport scales finite and non-zero and the
// guardband written; the vertex fetch counts equal and every fetch inside a buffer; a position location, the VPC stride
// equal in VPC_VS_PACK and PC_VS_OUT_CNTL, SP_VS_PRIMITIVE_CNTL.OUT the outputs named; the VARYING flags agreeing across
// their four copies; the barycentric and coordinate regids agreeing across HLSQ_CONTROL_3/4, GRAS_CNTL and
// RB_RENDER_CONTROL0; MSAA off in the three DEST registers; RB_CCU_CNTL written in this submission right after a
// CP_WAIT_FOR_IDLE with the sysmem shape; and, at the submission's end, a 4-word PC_CCU_FLUSH_COLOR_TS and a 4-word
// CACHE_FLUSH_TS after the last draw ("the colour stays in the CCU" otherwise). It rasterizes nothing: coverage, the
// edge rule, interpolation, the y orientation and the bytes are the phone's.
//
// A CP_BLIT (a render pass's Clear) is the one thing it carries out: the 2D engine's solid fill, after checking that its
// registers hold together -- RB_2D_BLIT_CNTL equal to GRAS_2D_BLIT_CNTL with SOLID_COLOR and all four mask bits,
// the format the same there, in RB_2D_DST_INFO and in SP_2D_DST_FORMAT, the intermediate format the one turnip picks
// for it (format_to_ifmt), the sRGB bits agreeing, a linear destination whose rectangle lies inside a buffer -- then
// RB_2D_SRC_SOLID_C0..3 packed into every pixel of GRAS_2D_DST_TL..BR in the format's memory order. Counted as a write
// the CCU holds, like a draw. The packing is this model's reading of the registers; whether the GPU packs the same
// way is again the phone's to say.
//
// A UBWC image (TILE6_3 with a flag buffer: a compressed texture) is not compressed here. The model keeps its pixels in
// its memory, in the RB's component order, each byte under a mask of its place, so that whatever reads that memory as
// linear rows -- a descriptor, a copy, an event blit, this processor -- reads noise; and it holds every register that
// names the image (a texture descriptor, RB_MRT with its flag buffer, the 2D engine's source and destination, the event
// blit) to the flag buffer, its pitch and layer and the data's pitch the first one named, and to WZYX, the one order of
// a tiled layout. Faults: a flag buffer not cleared before the GPU first named it (freedreno_resource.c:213-222 says
// why the driver clears it), linear rows over a UBWC image's buffer, a TILE6_3 colour target without its bit in
// RB_RENDER_CNTL.FLAG_MRTS (or a linear one with it), a UBWC texture sampled before anything wrote it, and a UBWC image
// through an IBO. A load or a copy out of an image nothing wrote reads zeros.
//
// Draw-state groups (CP_SET_DRAW_STATE, DRAW-STATE-PLAN.md A0) run as the command processor's firmware is known to run
// them (adreno_pm4.xml, turnip's tu_cs_emit_draw_state, afuc's emu-ds.c): 32 groups, each a block of COUNT words at an
// address with an enable mask of the modes it runs in (BINNING, GMEM, SYSMEM). A group set runs at the next draw
// (CP_DRAW_INDX_OFFSET, CP_DRAW_INDIRECT_MULTI) whose mode -- the binning pass, a GMEM tile, a sysmem pass -- its mask
// holds, in ascending group ID, before the draw's own checks; LOAD_IMMED runs it at the packet instead. A group set
// again to the address and count it last ran with is skipped unless DIRTY is set ("the firmware has an optimization
// which skips executing groups that are set to the same value as the last draw", tu_cmd_buffer.cc): the model makes
// the fewest re-runs the firmware is known to make, so a stream that leans on more fails here. DISABLE takes one group
// out, DISABLE_ALL_GROUPS every one; groups outlive a submission, as the hardware's do (both drivers' batch starts
// disable them all). A block may hold register writes and CP_LOAD_STATE6* alone. Faults: a group outside every buffer,
// of no words without DISABLE, or enabled in no mode. (CP_SET_MODE's value is not read: what it selects is not
// settled -- Gallium writes 1 for the binning pass and 0 otherwise -- and the markers already give the mode.)
//
// What it answers is what hakios's kernel driver answers (bsd/dev/hakios.adreno.c, hakios_gpu_parameter): GPU_ID 0,
// the chip id 0x06030500 with a speed bin above it, 512 KiB of GMEM, 550 MHz. And it fails as that kernel fails. A
// submission the GPU never finishes is a hang there, found by the wait's timeout alone (the GPU raises no fault for
// it, and none of the measured hangs set a fault register); then either the kernel resets the GPU and gives up what it
// had (boot-arg gpu_recover=1: the fence word is set to the last submission's number, so every wait ends, and FAULTS
// counts one more), or, without that, nothing is waited for again in that run. Both are here, RECOVERS choosing.
#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "arcturus-engine/a6xx.hpp"
#include "arcturus-engine/gpu.hpp"

namespace arcturus::engine {

class FakeGpu : public Transport {
public:
    // one CP_LOAD_STATE6_FRAG of constants, as a dispatch left it
    struct ConstLoad {
        uint32_t dstOffVec4, units;
        bool direct;
        std::vector<uint32_t> words;   // what was loaded: the packet's words, or memory's at the load
    };
    struct Dispatch {
        uint32_t groups[3] = {0, 0, 0};
        uint32_t local[3] = {0, 0, 0};
        uint64_t program = 0;
        uint32_t instrlen = 0, constlen = 0, ibos = 0;
        std::vector<ConstLoad> consts;
        // the texture state: SP_CS_TEX_COUNT, the sampler load's NUM_UNIT, the three tables' addresses (SP_CS_IBO,
        // SP_CS_TEX_CONST, SP_CS_TEX_SAMP), and the descriptors as read from memory at CP_EXEC_CS, so a test can hold
        // a field of them against the texture it bound
        uint32_t textureCount = 0, samplerCount = 0;
        uint64_t iboTable = 0, texConstTable = 0, texSampTable = 0;
        std::vector<a6xx::TexConst> ibo;
        std::vector<a6xx::TexConst> tex;
        std::vector<a6xx::TexSamp> samp;
    };
    // one draw as CP_DRAW_INDX_OFFSET found the registers and the loads, for a test to hold against the Texture and the
    // Draw it came from (nothing of it was rasterized)
    struct Draw {
        uint32_t primType = 0, sourceSelect = 0, visCull = 0;   // CP_DRAW_INDX_OFFSET_0's fields
        uint32_t lrzCntl = 0;                                    // GRAS_LRZ_CNTL
        uint32_t numInstances = 0, numIndices = 0;
        bool indexed = false;                       // the 7-word DMA form
        uint32_t indexSize = 0, maxIndices = 0;     // its INDEX_SIZE and MAX_INDICES
        uint64_t indexBase = 0;                     // INDX_BASE
        uint64_t vsProgram = 0, fsProgram = 0;      // SP_VS_OBJ_START / SP_FS_OBJ_START
        uint32_t vsInstrlen = 0, fsInstrlen = 0;    // SP_VS_INSTRLEN / SP_FS_INSTRLEN
        uint32_t vsConstlen = 0, fsConstlen = 0;    // HLSQ_VS_CNTL / HLSQ_FS_CNTL's CONSTLEN, decoded (<< 2), in vec4
        std::vector<ConstLoad> vsConsts, fsConsts;  // the ST6_CONSTANTS loads into each stage's block
        // the target as RB_MRT[0] names it: the format, swap and tile mode fields, the pitches in BYTES (decoded), the base
        uint32_t mrtFormat = 0, mrtSwap = 0, mrtTileMode = 0, mrtPitch = 0, mrtArrayPitch = 0;
        uint64_t mrtBase = 0;
        uint64_t mrtBases[8] = {};                  // every target's RB_MRT_BASE, 0 to mrtCount - 1 (mrtBase is [0])
        uint32_t mrtFormats[8] = {};
        uint32_t spFsMrtReg = 0;
        uint32_t renderComponents = 0, fsRenderComponents = 0;   // RB_RENDER_COMPONENTS, SP_FS_RENDER_COMPONENTS
        uint32_t mrtCount = 0;                      // RB_FS_OUTPUT_CNTL1.MRT (== SP_FS_OUTPUT_CNTL1.MRT)
        uint32_t samples = 1;                       // the DEST_MSAA_CNTL count: 1, 2 or 4
        uint32_t mrtControl = 0, mrtBlendControl = 0;   // RB_MRT_CONTROL[0] (blend bits, component enable), RB_MRT_BLEND_CONTROL[0]
        uint32_t fsTextureCount = 0, fsSamplerCount = 0;   // SP_FS_TEX_COUNT, the SB6_FS_TEX sampler load's NUM_UNIT
        uint64_t fsTexConst = 0;                          // SP_FS_TEX_CONST: where the texture descriptors were loaded from
        uint32_t vsTextureCount = 0, vsSamplerCount = 0;   // SP_VS_TEX_COUNT, the SB6_VS_TEX sampler load's NUM_UNIT
        uint64_t vsTexConst = 0;                          // SP_VS_TEX_CONST
        uint32_t prefetchCount = 0, prefetchCmd[4] = {};  // SP_FS_PREFETCH_CNTL.COUNT, SP_FS_PREFETCH_CMD[i]
        uint32_t depthCntl = 0;                           // RB_DEPTH_CNTL
        uint32_t vsUbos = 0, fsUbos = 0;                  // the UBO descriptors each stage loaded
        uint32_t gfxIbos = 0;                             // SP_IBO_COUNT: the 3D IBO table's size
        uint64_t depthBase = 0;                           // RB_DEPTH_BUFFER_BASE when a depth buffer is bound
        uint32_t windowScissor[4] = {};             // GRAS_SC_WINDOW_SCISSOR TL x, y, BR x, y (BR inclusive)
        uint32_t screenScissor[4] = {}, viewportScissor[4] = {};   // GRAS_SC_SCREEN_SCISSOR[0], GRAS_SC_VIEWPORT_SCISSOR[0]
        float viewport[6] = {};                     // GRAS_CL_VPORT[0]: xoffset, xscale, yoffset, yscale, zoffset, zscale
        uint32_t vertexIdRegid = 0;                 // VFD_CONTROL_1.REGID4VTX
        uint32_t vfdFetchCount = 0, vfdDecodeCount = 0;   // VFD_CONTROL_0
        uint32_t vertexIndexOffset = 0;             // VFD_INDEX_OFFSET
        uint32_t positionLoc = 0, strideInVpc = 0, vsOutCount = 0;   // VPC_VS_PACK.POSITIONLOC / .STRIDE_IN_VPC, SP_VS_PRIMITIVE_CNTL.OUT
        uint32_t numNonPosVar = 0;                  // VPC_CNTL_0.NUMNONPOSVAR
        uint32_t spFsOutputReg0 = 0;                // SP_FS_OUTPUT_REG[0]
        bool ccuFlushed = false, cacheFlushed = false;   // a 4-word PC_CCU_FLUSH_COLOR_TS / CACHE_FLUSH_TS followed it (set at the submission's end)
    };
    struct Stats {
        uint32_t submits = 0;
        uint32_t packets = 0;
        uint32_t faults = 0;        // submissions that stopped on a bad packet (each one a hang on the phone)
        uint32_t recoveries = 0;    // ... of which the GPU was reset after (what FAULTS answers)
        std::string lastFault;
        uint64_t wordsCopied = 0;
        uint32_t dispatches = 0;    // CP_EXEC_CS packets whose state held together (none of them run: see above)
        Dispatch lastDispatch;
        uint32_t draws = 0;         // CP_DRAW_INDX_OFFSET packets whose state held together (none of them rasterized)
        Draw lastDraw;
        uint32_t passes = 0;        // sysmem passes begun (CP_SET_MARKER RM6_DIRECT_RENDER)
        uint32_t fills = 0;         // CP_BLIT solid fills whose state held together: these ARE carried out, into the target's memory
        uint32_t copies = 0;        // CP_BLIT copies (render::encodeBlit), carried out texel for texel or bilinear
        uint32_t tiledFills = 0;    // ...of which into a TILE6_3 depth texture: judged, not written (the tiled order is not modelled)
        uint32_t tiles = 0;         // GMEM tiles begun (CP_SET_MARKER RM6_BIN_RENDER_START | USES_GMEM)
        uint32_t ubwcCopies = 0;   // 2D copies into a UBWC image
        uint32_t ubwcReads = 0;    // ...and out of one (a copy's source)
        uint32_t ubwcFills = 0;    // 2D solid fills into a UBWC image
        uint32_t ubwcLoads = 0, ubwcStores = 0;   // event blits between a UBWC image and GMEM
        uint32_t ubwcDraws = 0;    // draws whose colour targets include a UBWC one (RB_MRT TILE6_3 with its flag buffer)
        uint32_t ubwcSamples = 0;  // UBWC texture descriptors a draw or a dispatch read through
        uint32_t tileLoads = 0, tileStores = 0;   // event blits, carried out between memory and the model's GMEM
        uint32_t tileClears = 0;    // ...and clears in GMEM
        uint32_t binningPasses = 0, binnedDraws = 0, binData = 0;   // binning passes, the draws in them, tiles told their streams
        uint32_t condSkipped = 0;   // CP_COND_REG_EXEC bodies left out, their predicate false (a tile's conditional load or store)
        uint32_t groupsSet = 0;     // draw-state groups set (CP_SET_DRAW_STATE)
        uint32_t skippedDraws = 0;   // draws of tiles left out (setSkipInTiles)
        uint64_t storedPixels = 0;  // pixels the stores wrote: the whole target once, granule padding included, when the tiles tile it
        uint32_t groupsRun = 0;     // draw-state group blocks run (at a draw, or at once by LOAD_IMMED)
        std::vector<std::pair<uint32_t, uint32_t>> lastSubmitBos;   // the last submission's buffers: handle and flags, in its order
    };

    // ASYNC: submissions run on a thread of their own, after DELAY_US each, as the real GPU runs them after the call
    // has returned; otherwise at once, inside the submit call. RECOVERS: the kernel resets the GPU after a hang
    // (gpu_recover=1); false is the kernel without it, where the first hang ends every later wait at once.
    // The effective state a draw found, for the equivalence harness (DRAW-STATE-PLAN.md A0): every register, each
    // graphics stage's loads (its program, its constant file vec4 by vec4 with the last load winning, its sampler and
    // texture tables, its UBO descriptors), the 3D IBO table, the pseudo registers and the mode (1 binning, 2 GMEM,
    // 4 sysmem: CP_SET_DRAW_STATE's enable bits), keyed so that two draws compare key by key. Two words that make an
    // address inside a buffer (lo at key K, hi at K + 1) -- a 64-bit register of a6xx.xml (address-registers.inc) or one
    // the model reads as an address, a load's source, a UBO's base -- are kept by drawSnapshots() as an offset (at K) and the buffer (at K + 1:
    // 0xadd00000 | the order the draws first named it in; ADDRESSES holds those keys), so a stream that allocates more
    // or fewer buffers of its own (group blocks) still compares equal. Constants are compared as they are.
    struct DrawSnapshot {
        std::map<uint64_t, uint32_t> state;
        std::set<uint64_t> addresses;
        std::map<uint64_t, std::pair<uint32_t, uint32_t>> inBuffer;   // (as recorded) lo key -> buffer handle, offset
    };
    // the keys of DrawSnapshot::state beyond the registers (whose keys are their offsets)
    static constexpr uint64_t kKeyStage = 1ull << 32;   // + stage (1 VS, 2 FS) << 28 + one of these
    static constexpr uint64_t kKeyProgram = 0, kKeySamp = 0x10, kKeyTex = 0x18, kKeyTexDesc = 0x20, kKeySampDesc = 0x1000, kKeyUbo = 0x100000, kKeyConst = 0x200000;
    static constexpr uint64_t kKeyGfxIbo = 2ull << 32, kKeyGfxIboDesc = (2ull << 32) + 0x100;
    static constexpr uint64_t kKeyPseudo = 3ull << 32, kKeyMode = 4ull << 32, kKeyBorderColors = 5ull << 32;
    // The harness's side of a run of the tests: while one is installed every FakeGpu made records its draws and gives
    // them up in the order the GPUs were made (gpus(): the destroyed ones' and the live ones' as they are now).
    // REGROUP: each GPU moves the register writes and CP_LOAD_STATE6 packets right before each draw into draw-state
    // groups in memory of its own and runs those instead (regrouped() says how) -- turnip's shape of stream, made from
    // the driver's direct one, so every test's draws go through the group engine and must find what direct writes gave.
    struct Harness {
        bool regroup = false;
        std::vector<std::vector<DrawSnapshot>> done;   // by the order the GPUs were made, filled as each is destroyed
        std::vector<FakeGpu*> live;                     // ...the same index while it lives (nullptr once gone)
        uint64_t groupsRun = 0;                         // the destroyed GPUs' Stats::groupsRun, summed
        std::vector<std::vector<DrawSnapshot>> gpus();
    };
    static void setHarness(Harness* h);   // nullptr: none (the default)
    // the first difference between two runs' draws (GPU by GPU, draw by draw, key by key), or "" when there is none
    static std::string compareDraws(const std::vector<std::vector<DrawSnapshot>>& a, const std::vector<std::vector<DrawSnapshot>>& b);
    void recordDraws(bool on);                   // record each draw's effective state from now on
    std::vector<DrawSnapshot> drawSnapshots();   // the draws recorded so far, their buffers ranked
    void setRegroup(bool on);                    // what Harness::regroup does, for this GPU alone

    explicit FakeGpu(bool async = false, uint32_t delayUs = 0, bool recovers = true, uint32_t chipId = 0x06030500);
    ~FakeGpu() override;

    int call(uint32_t request, void* data, size_t size) override;
    void* map(uint32_t handle, uint64_t size) override;
    void unmap(uint32_t handle, void* address) override;
    int64_t nowNs() override;

    Stats stats();
    uint32_t liveBuffers();
    // room for BYTES of mapped buffers from now on: one more that does not fit is made and cannot be mapped, as on the phone
    // when a program's address space is full
    void setRoom(uint64_t bytes);
    // An IOSurface the kernel would know by ID: its pixels at OFFSET, ROW_BYTES apart, in a buffer of whole pages, which
    // kHakiosSurface hands out (the same handle while it is open, as the kernel does) and which outlives the buffer
    // (the surface owns the memory). CLIENT: a surface around a program's own memory, which the kernel refuses.
    void addSurface(uint32_t id, uint32_t width, uint32_t height, uint32_t rowBytes, uint32_t pixelFormat, uint32_t offset = 0, uint32_t planes = 1,
                    bool client = false);
    // surface ID made one the display reads compressed: BYTES of memory, zeroed, its row bytes the tiled data's pitch
    void compressSurface(uint32_t id, uint64_t bytes);
    std::vector<uint8_t> surfaceBytes(uint32_t id);   // the surface's whole memory as it is now
    std::vector<uint8_t> memory(uint64_t iova, uint64_t length);   // LENGTH bytes at a GPU address as they are now; empty outside every buffer
    void writeSurface(uint32_t id, uint64_t at, const void* bytes, uint64_t length);   // what another program drew there
    // stop running submissions until resume(): to see what a program does while the GPU is behind
    // the next N buffers the driver asks for hold 0xcd in every byte, as a kernel's recycled memory may, rather than the
    // zeros a fresh allocation has: what a test of the driver's own clearing needs
    void dirtyNextBuffers(uint32_t n);
    void pause();
    void resume();
    // what each binning pass leaves in every pipe's VSC_STATE (a bit for each bin a primitive reaches; nothing is
    // rasterized here, so the fake does not work it out): every bin by default, 0 for a pass that reaches none
    void setVscVisible(uint32_t bits) { vscVisible_ = bits; }
    // what CP_ALWAYS_ON_COUNTER goes on by besides: each tile drawn, each draw outside of tiles
    void setTicks(uint64_t tile, uint64_t draw) { tileTicks_ = tile, drawTicks_ = draw; }
    // the draws of a tile left out as the hardware leaves out those a tile's visibility stream does not have: the Nth
    // draw of each tile (N mod 32) is skipped when bit N of MASK is set -- neither its draw-state groups run nor the
    // draw itself. And what each draw drawn in a tile found (DrawSeen: the tile, its place in the tile, a hash of every
    // register and of both stages' loads), to set a stream that skips beside one that does not
    void setSkipInTiles(uint32_t mask) { skipInTiles_ = mask; }
    struct DrawSeen { uint32_t tile, draw; uint64_t state; std::map<uint32_t, uint32_t> regs; };
    std::vector<DrawSeen> drawsSeen();

    // what the kernel says about this GPU, for the fake to say the same and for a test to check it does
    static constexpr uint64_t kChipId = 0x06030500;      // dt qcom,chipid: an A635-family part, "Adreno 7c+ Gen 3" to Mesa
    static constexpr uint64_t kSpeedBin = 0x75;          // the phone's fuse value above the chip id, as the probe read it
                                                         // (0x7506030500 on 28 October); Mesa's named row for this part
    static constexpr uint64_t kGmemBytes = 512 * 1024;
    static constexpr uint64_t kMaxFrequencyHz = 550000000;

private:
    struct UboDescriptor {
        uint64_t base;
        uint32_t vec4s;
    };
    struct Buffer {
        uint64_t iova;
        std::vector<uint8_t> bytes;
    };
    struct Job {
        uint32_t fence;
        std::vector<std::pair<uint64_t, uint32_t>> ibs;   // the submission's command buffers, (address, words), run in order
    };
    // what a dispatch has loaded so far, for CP_EXEC_CS to be checked against
    struct CsState {
        bool programLoaded = false;
        uint64_t programFrom = 0;
        uint32_t programUnits = 0;
        bool ibosLoaded = false;
        bool ibosBindless = false;   // A730: the prefetch named bindless set 0 (SS6_BINDLESS), not an address
        uint64_t ibosFrom = 0;
        uint32_t iboUnits = 0;
        std::vector<UboDescriptor> ubos;   // the ST6_UBO loads into SB6_CS_SHADER, by UBO index
        // the two loads into SB6_CS_TEX: ST6_SHADER is samplers (16 bytes a unit), ST6_CONSTANTS textures (64)
        bool sampLoaded = false;
        uint64_t sampFrom = 0;
        uint32_t sampUnits = 0;
        bool texLoaded = false;
        uint64_t texFrom = 0;
        uint32_t texUnits = 0;
        std::vector<ConstLoad> consts;
    };

    // what a graphics stage has loaded so far (its SB6_xS_SHADER and SB6_xS_TEX blocks), for CP_DRAW_INDX_OFFSET
    struct StageLoads {
        bool programLoaded = false;
        uint64_t programFrom = 0;
        uint32_t programUnits = 0;
        std::vector<ConstLoad> consts;   // this draw's loads (emptied at each draw: what its constlen is checked against)
        // ...and the constant file as every load since the stage's last HLSQ_INVALIDATE_CMD left it, word by word: what
        // the next draw finds, loaded by it or not -- a draw whose program groups the firmware skips (turnip's VS and FS
        // groups hold the immediates) runs with what the draw before it loaded. The equivalence harness compares this.
        std::map<uint32_t, uint32_t> constFile;
        bool sampLoaded = false, texLoaded = false;
        uint64_t sampFrom = 0, texFrom = 0;
        uint32_t sampUnits = 0, texUnits = 0;
        std::vector<UboDescriptor> ubos;   // the ST6_UBO loads into the stage's block, by UBO index
    };

    uint8_t* at(uint64_t iova, uint64_t length);
    bool executeWords(const uint32_t* w, uint32_t words, int depth);   // execute's loop, over words already fetched
    // the draw-state groups: set by CP_SET_DRAW_STATE, run at a draw in its mode (runGroups)
    struct Group {
        bool active = false, dirty = false;
        uint32_t count = 0, mask = 0;   // MASK: word 0's BINNING/GMEM/SYSMEM bits >> 20
        uint64_t address = 0;
        bool ran = false;               // what it last ran with, for the firmware's skip of a group set the same
        uint32_t ranCount = 0;
        uint64_t ranAddress = 0;
    };
    Group groups_[32];
    bool inGroup_ = false;   // running a group's block: registers and CP_LOAD_STATE6* alone
    bool setDrawState(const uint32_t* p, uint32_t count);
    bool runGroup(uint32_t id);
    bool runGroups();
    uint32_t drawMode() const { return binning_ ? 1u : inTile_ ? 2u : 4u; }
    // the harness: the draws recorded (recordDraws) and the streams rewritten into groups (setRegroup)
    bool recording_ = false, regroup_ = false;
    mutable std::set<uint32_t> addressRegs_;   // registers the model has read as the low half of an address
    bool isAddressKey(uint64_t k) const;
    std::vector<DrawSnapshot> snapshots_;
    uint32_t handleOf(uint64_t iova, uint64_t* offset) const;   // the buffer IOVA is inside, 0 when none
    void snapshot();
    std::vector<uint32_t> regrouped(const uint32_t* w, uint32_t words);
    static constexpr uint64_t kGroupArena = 0xf000000000ull;   // where regrouped()'s blocks live: no buffer of the kernel's
    std::vector<uint32_t> arena_;                               // ...their words
    std::map<std::vector<uint32_t>, uint64_t> arenaBlocks_;     // ...one block for each content
    Harness* harness_ = nullptr;   // the harness this GPU was made under, and its index there
    size_t harnessIndex_ = 0;
    void run(const Job& job);
    bool execute(uint64_t address, uint32_t words, int depth);
    // CP_LOAD_STATE6_FRAG, _GEOM or the plain form (OPCODE), keyed on its state block
    bool loadState(uint32_t opcode, const uint32_t* p, uint32_t count);
    bool execCs(const uint32_t* p, uint32_t count, bool indirect = false);
    bool execDraw(const uint32_t* p, uint32_t count);
    // CP_BLIT: a solid fill only, judged against the 2D registers and then written into memory as the 2D engine would
    bool execBlit(const uint32_t* p, uint32_t count);
    // one graphics stage's program and constants at the draw: the rules CP_EXEC_CS applies to the compute stage's
    bool checkStageProgram(const char* what, const StageLoads& xs, uint32_t instrlenReg, uint32_t objStartReg, uint32_t hlsqCntl, uint32_t spConfig,
                           uint32_t* instrlen, uint64_t* program, uint32_t* constlen);
    // a 2D descriptor's rule (a texture of the texture table when SAMPLED, an image at an IBO slot otherwise)
    bool check2d(const uint32_t* d, const char* what, uint32_t i, bool sampled);
    bool checkIboDescriptors(uint64_t table, uint32_t nibo);
    bool checkSampler(const uint32_t* d, uint32_t i);
    uint32_t reg(uint32_t r, uint32_t word = 0) const;
    uint64_t reg64(uint32_t r) const;
    void fault(const std::string& why);
    void hung();
    void worker();

    std::mutex lock_;
    std::condition_variable changed_;
    std::map<uint32_t, Buffer> buffers_;
    struct Surface {
        uint32_t width, height, rowBytes, pixelFormat, offset, planes;
        bool client;
        std::vector<uint8_t> bytes;   // while no buffer is open over it
        uint32_t handle = 0;          // the open buffer's, 0 when none
        bool compressed = false;      // compressSurface()
    };
    std::map<uint32_t, Surface> surfaces_;
    std::map<uint32_t, uint64_t> host_;   // a buffer of the caller's own memory -> where that is (copied in and out about a run)
    std::map<uint32_t, uint32_t> bufferSurface_;   // an open surface buffer's handle -> the surface's ID
    std::set<uint32_t> queues_;
    // one counter for every queue, as the kernel keeps it (it reads no queue id): the last fence handed out, the last done
    uint32_t submitted_ = 0, completed_ = 0;
    std::set<uint32_t> hungFences_;             // the submissions that stopped: their own waits fail, later ones pass
    bool wedged_ = false;                       // (RECOVERS false) after a hang: every wait fails at once
    std::deque<Job> jobs_;
    std::map<uint32_t, uint32_t> regs_;         // every register written, as written (type-4 packets)
    std::set<uint32_t> written_;                // ...of which those written in the submission running now
    CsState cs_;
    StageLoads vs_, fs_;
    bool gfxIbosLoaded_ = false;   // the 3D IBO table's load into SB6_IBO in this submission
    uint64_t gfxIbosFrom_ = 0;
    uint32_t gfxIboUnits_ = 0;
    // what a draw needs of the submission so far: the marker that begins a sysmem pass, RB_CCU_CNTL written (right after a
    // CP_WAIT_FOR_IDLE), and whether the last packet was that WFI; and what the submission's end needs of a draw: the
    // two 4-word flushes after the last one
    bool passBegun_ = false, ccuCntlWritten_ = false, ccuCntlAfterWfi_ = false, lastWasWfi_ = false;
    // inside a GMEM tile (between RM6_BIN_RENDER_START | USES_GMEM and RM6_BIN_RENDER_END), and GMEM itself: what the
    // event blits load and store (the draws rasterize nothing, so a tile holds what its load put there)
    bool inTile_ = false;
    // The UBWC images the GPU has named, by the address of their data (fake_gpu.cpp: "UBWC images" says how the model
    // keeps them): the flag buffer every register naming the image must name too, its pitch and layer size in bytes as
    // each register decodes to (0: none named the layer yet), the data's pitch, and whether anything has written it
    struct Ubwc {
        uint64_t flags = 0;
        uint32_t flagPitch = 0, flagLayer = 0;
        uint64_t pitch = 0;
        bool written = false;
    };
    std::map<uint64_t, Ubwc> ubwc_;
    // the image at BASE as WHO names it (its flag buffer at FLAGS, of FLAG_PITCH bytes a row and FLAG_LAYER a layer, 0 when
    // the register has no layer field; the data PITCH bytes a row): the one named before, or a new one whose flag buffer
    // the driver cleared; nullptr after a fault
    Ubwc* ubwcImage(uint64_t base, uint64_t flags, uint32_t flagPitch, uint32_t flagLayer, uint64_t pitch, const std::string& who);
    // a fault when BASE, read or written as linear rows, lies in the buffer of a UBWC image
    bool linearOverUbwc(uint64_t base, const std::string& who);
    // the model's stand-in for compression: N bytes at AT of the image at BASE turned into (or back from) what the
    // memory holds
    static void ubwcCode(uint64_t base, uint64_t at, uint8_t* p, uint64_t n);
    uint32_t dirtyNext_ = 0;
    uint64_t room_ = ~0ull;
    // the copy of execBlit, into IMAGE when the destination is a UBWC one
    bool execCopy(uint32_t fmt, uint32_t bpp, uint32_t ifmt, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, uint64_t base, uint64_t pitch, bool tiled,
                  Ubwc* image);
    uint64_t pseudo_[11] = {};   // the A7XX command processor's pseudo registers CP_SET_PSEUDO_REG set (8-10: the VSC streams)
    uint32_t binQueued_ = 0;   // tiles' streams handed over (CP_SET_BIN_DATA5*) and not yet let go by RM6_BIN_END_OF_DRAWS
    bool binning_ = false;   // between RM6_BIN_VISIBILITY and the first tile: the draws only bin
    std::vector<uint8_t> gmem_;
    uint32_t chipId_;
    // HLSQ_INVALIDATE_CMD where this chip has it (the A7XX moved it): a write of it empties the stages' constant files
    uint32_t hlsqInvalidate_ = 0;
    bool gen7Thread_ = false, gen7ComputeDirty_ = false, gen7BlitDirty_ = false;
    uint64_t lrzCleared_ = 0;   // the LRZ buffer the submission's last LRZ_CLEAR was for
    bool gen7BatchReady(bool draw = false);
    bool gen7DrawReady();
    uint32_t skipInTiles_ = 0, tileDraws_ = 0;   // setSkipInTiles; the draws met in this tile so far
    std::vector<DrawSeen> seen_;
    uint64_t stateHash() const;
    bool tileDraw(int depth);   // a draw in a tile: false when it is skipped (setSkipInTiles), with its groups
    uint32_t vscVisible_ = ~0u;   // setVscVisible
    bool predicate_ = false, predicateSet_ = false;   // CP_REG_TEST's result, for CP_COND_REG_EXEC
    uint32_t ocMem_[48] = {};                          // the A7XX command processor's on-chip memory (CP_MEM_TO_OC_MEM)
    bool tileState(uint32_t* binW, uint32_t* binH, uint32_t win[4]);
    bool eventBlit();
    uint64_t tileTicks_ = 0, drawTicks_ = 0;    // setTicks
    uint64_t alwaysOn_ = 0;     // CP_ALWAYS_ON_COUNTER as the fake keeps it: one more at each CP_REG_TO_MEM of it
    uint32_t drawsInSubmission_ = 0, drawsWithoutCcuFlush_ = 0, drawsWithoutCacheFlush_ = 0, drawsWithoutDepthFlush_ = 0;
    // the running sample count ZPASS_DONE copies out (an occlusion query's snapshots). The model has no rasterizer, so
    // a draw counts one sample per index it submits, times its instances: enough to tell begin from end and the
    // query's arithmetic from a wrong one; how many samples a real draw passes is the phone's (probe 9q)
    uint64_t samples_ = 0;
    uint32_t nextHandle_ = 1, nextQueue_ = 1;
    uint64_t nextIova_ = 0x100000000ull;
    Stats stats_;
    bool async_, paused_ = false, quit_ = false, recovers_;
    uint32_t delayUs_;
    std::thread thread_;
};

}  // namespace arcturus::engine
