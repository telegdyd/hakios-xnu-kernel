// The A730 model validates commands/descriptors; it does not execute ir3 ISA.
// Mutation cases must fail independently of the encoder's success cases.
#include <cstring>
#include <map>
#include "arcturus-engine/command.hpp"
#include "arcturus-engine/fake_gpu.hpp"
#include "arcturus-engine/gen7.hpp"
#include "arcturus-engine/lrz.hpp"
#include "arcturus-engine/texture.hpp"
#include "fixtures/a730/end_only.hpp"
#include "fixtures/a730/fill_id.hpp"
#include "fixtures/a730/fill_id_air.hpp"
#include "fixtures/a730/tri_flat_fs_air.hpp"
#include "fixtures/a730/tri_flat_vs_air.hpp"
#include "fixtures/a730/tri_color_vs_air.hpp"
#include "fixtures/a730/tri_tex_fs_air.hpp"
#include "fixtures/a730/tri_dpos_vs_air.hpp"
#include "fixtures/a730/tex_col16_air.hpp"
#include "fixtures/a730/tex_fill_h_air.hpp"
#include "fixtures/a730/tex_fill_air.hpp"
#include "fixtures/a730/tri_fb_fs_air.hpp"
#include "fixtures/a730/tri_mrt_fs_air.hpp"
#include "arcturus-engine/render.hpp"
#include <cstdio>
#include <cstdlib>
#include "test.hpp"

using namespace arcturus::engine;

namespace {
struct Rig {
    FakeGpu* fake;
    Gpu gpu;
    std::shared_ptr<CommandQueue> queue;
    Rig() : gpu([&] {
        auto f = std::make_unique<FakeGpu>(false, 0, true, kChipA730.id);
        fake = f.get(); return f;
    }()) {
        std::string why;
        queue = CommandQueue::make(gpu, &why);
        CHECK(queue != nullptr);
    }
    std::shared_ptr<Buffer> buffer(uint64_t bytes) {
        std::string why;
        auto b = newBuffer(gpu, bytes, &why);
        CHECK(b != nullptr); return b;
    }
};

void finish(const std::shared_ptr<CommandBuffer>& cb) {
    cb->commit(); cb->waitUntilCompleted();
    if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s\n", cb->error().c_str());
    CHECK_EQ(cb->status(), CommandBuffer::kCompleted);
}
}

TEST(a730_queue_dispatches_and_reopens_without_losing_chip_state) {
    Rig r;
    const uint32_t groups[3] = {2, 1, 1};
    for (unsigned round = 0; round < 3; ++round) {
        auto cb = r.queue->commandBuffer();
        CHECK(cb->dispatch(kernels::a730_end_only, groups, nullptr, std::vector<Binding>{}));
        finish(cb);
        r.queue.reset();
        std::string why;
        r.queue = CommandQueue::make(r.gpu, &why);
        CHECK(r.queue != nullptr);
    }
    CHECK_EQ(r.fake->stats().dispatches, 3u);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// CoreAnimation's compute blurs and compute_clear store into textures made for render targets and reads alone. Refused for
// a compressed one, their dispatches were left out and the Control Center's glass had holes (RAM run of 2026-12-25)
TEST(a730_kernels_store_into_a_compressed_render_target_and_sample_it) {
    Rig r;
    TextureDesc d;
    d.format = PixelFormat::kBGRA8Unorm;
    d.width = 64;
    d.height = 32;
    d.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    d.compressed = true;
    std::string why;
    auto c = Texture::make(r.gpu, d, &why);
    if (c == nullptr && why.find("this build has none") != std::string::npos) {
        std::printf("       (no Mesa in this build: %s; not run)\n", why.c_str());
        return;
    }
    CHECK(c != nullptr);
    if (c == nullptr) return;
    CHECK(c->compressed() && c->storable());
    const a6xx::TexConst image = c->storageDescriptor(), view = c->sampledDescriptor();
    CHECK_EQ((image.dword[0] & a6xx::A6XX_TEX_CONST_0_TILE_MODE__MASK) >> a6xx::A6XX_TEX_CONST_0_TILE_MODE__SHIFT, uint32_t(a6xx::TILE6_3));
    CHECK_EQ((image.dword[0] & a6xx::A6XX_TEX_CONST_0_SWAP__MASK) >> a6xx::A6XX_TEX_CONST_0_SWAP__SHIFT, uint32_t(a6xx::WZYX));
    CHECK((image.dword[3] & a6xx::A6XX_TEX_CONST_3_FLAG) != 0 && (uint64_t(image.dword[7]) | uint64_t(image.dword[8]) << 32) == c->flagAddress());
    CHECK(image.dword[4] == view.dword[4] && image.dword[9] == view.dword[9] && image.dword[10] == view.dword[10]);

    Kernel fill = kernels::a730_fill_id_air;
    fill.name = "compute_clear_like";
    fill.numUboRanges = 0;
    fill.numSsbos = 0;
    fill.numIbos = 1;
    fill.numSamp = 1;
    fill.numTextureSlots = 0;
    fill.samplerMask = 0;
    for (uint32_t i = 0; i < kMaxTextureSlots; i++) fill.textures[i] = KernelTexture{};
    fill.textures[0] = KernelTexture{kTexImage, kTexDim2D, 0, kElemFloat, 32, 0, 1, 0, 0};
    Kernel read = fill;
    read.name = "tex_sample_like";
    read.numSsbos = 1;
    read.numTextureSlots = 1;
    read.samplerMask = 1;
    read.textures[0] = KernelTexture{kTexSampled, kTexDim2D, 0, kElemFloat, 0, 1, 0, 0, 0};
    Sampler s;
    CHECK(makeSampler(SamplerDesc{}, &s, &why));
    auto out = r.buffer(8192);
    const uint32_t groups[3] = {1, 1, 1}, local[3] = {8, 8, 1};
    auto cb = r.queue->commandBuffer();
    Bindings into, from;
    into.textures = {c.get()};
    from.buffers = {Binding{out.get(), 0}};
    from.textures = {c.get()};
    from.samplers = {&s};
    CHECK(cb->dispatch(fill, groups, local, into));
    CHECK(cb->dispatch(read, groups, local, from));
    if (!cb->error().empty()) std::printf("       %s\n", cb->error().c_str());
    finish(cb);
    CHECK_EQ(r.fake->stats().faults, 0u);
    CHECK_EQ(r.fake->stats().ubwcSamples, 1u);
}

TEST(a730_batch_start_matches_mesa_packet_order_and_key_registers) {
    pm4::Stream stream(kChipA730.id);
    gen7::batchStart(stream);
    const auto& words = stream.words();
    CHECK_EQ(words[0], pm4::type7(0x17, 1));
    CHECK_EQ(words[1], 0x08000001u);
    const uint32_t expectedEvents[] = {25, 24, 40, 51};
    for (unsigned i = 0; i < 4; ++i) {
        CHECK_EQ(words[2 + 2 * i], pm4::type7(0x46, 1));
        CHECK_EQ(words[3 + 2 * i], expectedEvents[i]);
    }
    bool cache = false, sp = false, preamble = false;
    for (size_t i = 0; i < words.size();) {
        const auto h = pm4::decode(words[i]);
        if (h.kind == pm4::Header::kRegisters) {
            if (h.reg == 0x0e17) cache = words[i + 1] == 0x00840004;
            if (h.reg == 0xae08) sp = words[i + 1] == 0x2400;
            if (h.reg == a6xx::REG_A6XX_SP_FS_CTRL_REG0) preamble = words[i + 1] == 0;
            CHECK(h.reg != 0x9107); // no A6xx VPC_UNKNOWN_9107 write over gen7 PC_RASTER_CNTL
        }
        i += h.count + 1;
    }
    CHECK(cache && sp && preamble);
    CHECK_EQ(sizeof(gen7::kMagic) / sizeof(gen7::kMagic[0]), 42u);
}

TEST(a730_cp_copy_and_2d_byte_copy_preserve_guards) {
    Rig r;
    auto src = r.buffer(512), dst = r.buffer(512);
    std::memset(src->contents(), 0x63, 512);
    std::memset(dst->contents(), 0xad, 512);
    auto cb = r.queue->commandBuffer();
    CHECK(cb->copy(*src, 4, *dst, 8, 64));
    CHECK(cb->copy(*src, 1, *dst, 101, 73));
    finish(cb);
    if (r.fake->stats().faults) std::printf("       fake: %s\n", r.fake->stats().lastFault.c_str());
    const auto* bytes = static_cast<const uint8_t*>(dst->contents());
    for (unsigned i = 0; i < 512; ++i) {
        CHECK_EQ(bytes[i], ((i >= 8 && i < 72) || (i >= 101 && i < 174)) ? 0x63 : 0xad);
    }
}

TEST(a730_air_dispatches_direct_and_indirect_with_four_core_private_memory) {
    Rig r;
    auto out = r.buffer(4096), constant = r.buffer(16), args = r.buffer(16);
    std::memset(constant->contents(), 0, 16);
    auto* counts = static_cast<uint32_t*>(args->contents());
    counts[0] = 2; counts[1] = 1; counts[2] = 1;
    Bindings bindings;
    bindings.buffers = {{out.get(), 0}, {constant.get(), 0}};
    for (const uint32_t y : {1u, 2u, 4u, 8u}) {
        auto cb = r.queue->commandBuffer();
        const uint32_t groups[3] = {2, 1, 1}, local[3] = {8, y, 1};
        CHECK(cb->dispatch(kernels::a730_fill_id_air, groups, local, bindings));
        CHECK(cb->dispatchIndirect(kernels::a730_fill_id_air, *args, 0, local, bindings));
        finish(cb);
        CHECK_EQ(r.fake->stats().lastDispatch.local[1], y);
    }
    PrivateMemory memory;
    std::string why;
    auto scratch = r.queue->privateMemory(512, false, &memory, &why);
    CHECK(scratch != nullptr);
    if (scratch) CHECK_EQ(scratch->length(), uint64_t(memory.perSp) * 4);
    CHECK_EQ(r.fake->stats().dispatches, 8u);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

TEST(a730_2d_clear_and_texture_copy_use_gen7_offsets_and_events) {
    Rig r;
    TextureDesc desc;
    desc.width = 9; desc.height = 7;
    desc.format = PixelFormat::kRGBA8Unorm;
    desc.usage = kTextureUsageRenderTarget | kTextureUsageRead | kTextureUsageWrite;
    std::string why;
    auto src = Texture::make(r.gpu, desc, &why), dst = Texture::make(r.gpu, desc, &why);
    CHECK(src != nullptr && dst != nullptr);
    if (!src || !dst) return;
    RenderPass pass;
    pass.color0 = src.get(); pass.load = LoadAction::kClear;
    pass.clearColor[0] = 1; pass.clearColor[1] = 0; pass.clearColor[2] = 1; pass.clearColor[3] = 1;
    auto cb = r.queue->commandBuffer();
    CHECK(cb->clear(pass));
    CHECK(cb->blit(*src, 0, {0, 0, 9, 7}, *dst, 0, {0, 0, 9, 7}, false));
    finish(cb);
    if (r.fake->stats().faults) std::printf("       fake: %s\n", r.fake->stats().lastFault.c_str());
    uint8_t pixels[9 * 7 * 4]{};
    CHECK(dst->read(0, 0, 0, 9, 7, pixels, 9 * 4, &why));
    for (unsigned i = 0; i < sizeof(pixels); ++i) CHECK_EQ(pixels[i], i % 4 == 1 ? 0 : 255);
}

// The A730's IBOs are bindless set 0 (compute.cpp; GPU-PLAN.md, 10 November): the dispatch marks SP_CS_CONFIG
// BINDLESS_IBO, points SP_CS_BINDLESS_BASE[0] at its table with 64-byte descriptors and prefetches from set 0. The fake
// takes that and refuses the A6xx's non-bindless form, a cleared config bit and a base without its descriptor size.
TEST(a730_ibos_are_bindless_set_0_and_non_bindless_is_refused) {
    Rig r;
    auto out = r.buffer(4096), program = r.buffer(4 * kernels::a730_fill_id.numWords), table = r.buffer(compute::kTableBytes),
         commands = r.buffer(65536);
    std::memcpy(program->contents(), kernels::a730_fill_id.words, 4 * kernels::a730_fill_id.numWords);
    pm4::Stream stream(kChipA730.id);
    std::string why;
    const uint32_t groups[3] = {16, 1, 1}, local[3] = {64, 1, 1}, imm[4] = {0x1234, 0, 0, 0};
    CHECK(compute::encode(stream, kernels::a730_fill_id, groups, local, std::vector<Binding>{{out.get(), 0}}, imm, program->gpuAddress(),
                          table->gpuAddress(), static_cast<uint8_t*>(table->contents()), &why));
    auto submit = [&](const std::vector<uint32_t>& words) {
        std::memcpy(commands->contents(), words.data(), 4 * words.size());
        uint32_t fence = 0;
        const int error = r.gpu.submit(0, commands->bo(), 0, uint32_t(words.size()),
                                       {{&program->bo(), false}, {&table->bo(), true}, {&out->bo(), true}}, &fence);
        return error ? error : r.gpu.wait(0, fence, 1000000000);
    };
    CHECK_EQ(submit(stream.words()), 0);
    CHECK_EQ(r.fake->stats().lastDispatch.ibos, 1u);
    CHECK_EQ(r.fake->stats().lastDispatch.iboTable, table->gpuAddress() + compute::kTableIbosAt);
    const uint32_t config = legacyRegisterOffset(kChipA730, a6xx::REG_A6XX_SP_CS_CONFIG);
    // 0: the prefetch non-bindless, from the table's address (the A6xx's form); 1: SP_CS_CONFIG without BINDLESS_IBO;
    // 2: SP_CS_BINDLESS_BASE[0] without its 64-byte descriptor size
    for (unsigned mutation = 0; mutation < 3; ++mutation) {
        auto words = stream.words(); bool changed = false;
        for (size_t i = 0; i < words.size() && !changed;) {
            const auto h = pm4::decode(words[i]);
            if (h.kind == pm4::Header::kRegisters) {
                if (mutation == 1 && h.reg == config) { words[i + 1] &= ~a6xx::A6XX_SP_CS_CONFIG_BINDLESS_IBO; changed = true; }
                if (mutation == 2 && h.reg == 0xa9e8) { words[i + 1] &= ~3u; changed = true; }
            }
            if (mutation == 0 && h.kind == pm4::Header::kCommand && h.opcode == a6xx::CP_LOAD_STATE6_FRAG &&
                words[i + 1] == a6xx::loadState6_0(0, a6xx::ST6_IBO, a6xx::SS6_BINDLESS, a6xx::SB6_CS_SHADER, 1)) {
                const uint64_t from = table->gpuAddress() + compute::kTableIbosAt;
                words[i + 1] = a6xx::loadState6_0(0, a6xx::ST6_IBO, a6xx::SS6_INDIRECT, a6xx::SB6_CS_SHADER, 1);
                words[i + 2] = uint32_t(from); words[i + 3] = uint32_t(from >> 32);
                changed = true;
            }
            i += h.count + 1;
        }
        CHECK(changed);
        const int error = submit(words);
        if (!error) std::printf("       mutation %u was accepted\n", mutation);
        CHECK(error != 0);
    }
    CHECK_EQ(submit(stream.words()), 0);
}

TEST(a730_dispatch_mutations_fail_instead_of_validating_a6xx_state) {
    Rig r;
    auto program = r.buffer(4 * kernels::a730_end_only.numWords), table = r.buffer(compute::kTableBytes), commands = r.buffer(65536);
    std::memcpy(program->contents(), kernels::a730_end_only.words, 4 * kernels::a730_end_only.numWords);
    pm4::Stream stream(kChipA730.id);
    std::string why;
    const uint32_t groups[3] = {1, 1, 1}, local[3] = {1, 1, 1};
    Kernel kernel = kernels::a730_end_only;
    kernel.localSizeVariable = true;
    CHECK(compute::encode(stream, kernel, groups, local, std::vector<Binding>{}, nullptr, program->gpuAddress(), table->gpuAddress(),
                           static_cast<uint8_t*>(table->contents()), &why));
    auto submit = [&](const std::vector<uint32_t>& words) {
        std::memcpy(commands->contents(), words.data(), 4 * words.size());
        uint32_t fence = 0;
        const int error = r.gpu.submit(0, commands->bo(), 0, uint32_t(words.size()), {{&program->bo(), false}, {&table->bo(), true}}, &fence);
        return error ? error : r.gpu.wait(0, fence, 1000000000);
    };
    CHECK_EQ(submit(stream.words()), 0);
    // One mutation per fault: old HLSQ offset; wrong SP thread-size bit;
    // stale local size; corrupted magic state; missing write-enabled flag;
    // missing final cache clean; legacy event flags; wrong thread selection.
    for (unsigned mutation = 0; mutation < 11; ++mutation) {
        auto words = stream.words(); bool changed = false;
        for (size_t i = 0; i < words.size();) {
            const auto h = pm4::decode(words[i]);
            if (!changed && h.kind == pm4::Header::kRegisters) {
                if (mutation == 0 && h.reg == 0xa9cd) { words[i] = pm4::type4(0xb990, h.count); changed = true; }
                if (mutation == 1 && h.reg == 0xa9c3) { words[i + 1] ^= 0x200; changed = true; }
                if (mutation == 2 && h.reg == 0xa9df) { words[i + 1] ^= 4; changed = true; }
                if (mutation == 3 && h.reg == 0xae08) { words[i + 1] ^= 1; changed = true; }
                if (mutation == 8 && h.reg == 0x88e5) { words[i + 1] ^= 4; changed = true; }
                if (mutation == 9 && h.reg == 0xa9c5) { words[i] = pm4::type4(0xa9b2, h.count); changed = true; }
            }
            if (!changed && h.kind == pm4::Header::kCommand && h.opcode == 0x46 && h.count == 4) {
                if (mutation == 4) { words[i + 1] &= ~0x08000000u; changed = true; }
                if (mutation == 5 && (words[i + 1] & 0xff) == 0x31) { words[i + 1] = 0x0800003f; changed = true; }
                if (mutation == 6) { words[i + 1] |= 0x40000000; changed = true; }
            }
            if (!changed && mutation == 7 && h.kind == pm4::Header::kCommand && h.opcode == 0x17) {
                words[i + 1] = 2; changed = true;
            }
            if (!changed && mutation == 10 && h.kind == pm4::Header::kCommand && h.opcode == a6xx::CP_EXEC_CS) {
                const uint32_t preload[] = {
                    pm4::type7(a6xx::CP_LOAD_STATE6_FRAG, 3),
                    a6xx::loadState6_0(0, a6xx::ST6_SHADER, a6xx::SS6_INDIRECT, a6xx::SB6_CS_SHADER, 1),
                    uint32_t(program->gpuAddress()), uint32_t(program->gpuAddress() >> 32)};
                words.insert(words.begin() + i, std::begin(preload), std::end(preload));
                changed = true;
                break;
            }
            i += h.count + 1;
        }
        CHECK(changed);
        const int error = submit(words);
        if (!error) std::printf("       mutation %u was accepted\n", mutation);
        CHECK(error != 0);
    }
    CHECK_EQ(submit(stream.words()), 0); // recovery must not poison the next submission
}

// The first A730 draw (GPU-PLAN.md section 6 step 4): tri_flat into 64x64 RGBA8 in sysmem, encoded as one whole pass.
// The stream must carry the state freedreno writes for FD730 (device-info/2026-11-08-initial/metal-a730-draw/tri.txt,
// recorded under the drm-shim), name no A6XX-only register, and keep the A6XX's preload out. HAKIOS_A730_RD=FILE
// writes the stream, the programs and the table as an .rd for Mesa's cffdump to decode beside freedreno's.
namespace {
void writeRd(const char* path, const std::vector<std::pair<uint64_t, std::vector<uint32_t>>>& buffers, uint64_t streamAt, uint32_t streamWords) {
    FILE* f = std::fopen(path, "wb");
    if (f == nullptr) return;
    auto section = [&](uint32_t type, const void* data, uint32_t bytes) {
        std::fwrite(&type, 4, 1, f);
        std::fwrite(&bytes, 4, 1, f);
        std::fwrite(data, 1, bytes, f);
    };
    const uint64_t chip = kChipA730.id;
    section(14, &chip, 8);   // RD_CHIP_ID
    for (const auto& [at, words] : buffers) {
        const uint32_t addr[3] = {uint32_t(at), uint32_t(4 * words.size()), uint32_t(at >> 32)};
        section(3, addr, 12);                                    // RD_GPUADDR
        section(12, words.data(), uint32_t(4 * words.size()));   // RD_BUFFER_CONTENTS
    }
    const uint32_t cmd[3] = {uint32_t(streamAt), streamWords, uint32_t(streamAt >> 32)};
    section(6, cmd, 12);   // RD_CMDSTREAM_ADDR
    std::fclose(f);
}
// the value of the last type-4 write covering REG
uint32_t lastWrite(const std::vector<uint32_t>& w, uint32_t reg, bool* found = nullptr) {
    uint32_t v = ~0u;
    if (found) *found = false;
    for (size_t i = 0; i < w.size();) {
        const pm4::Header h = pm4::decode(w[i]);
        if (h.kind == pm4::Header::kRegisters && reg >= h.reg && reg < h.reg + h.count) {
            v = w[i + 1 + (reg - h.reg)];
            if (found) *found = true;
        }
        i += 1 + h.count;
    }
    return v;
}
bool hasPacket(const std::vector<uint32_t>& w, uint32_t opcode, uint32_t firstWord, uint32_t mask) {
    for (size_t i = 0; i < w.size();) {
        const pm4::Header h = pm4::decode(w[i]);
        if (h.kind == pm4::Header::kCommand && h.opcode == opcode && h.count != 0 && (w[i + 1] & mask) == firstWord) return true;
        i += 1 + h.count;
    }
    return false;
}
}  // namespace

TEST(a730_tri_flat_sysmem_draw_carries_freedreno_state) {
    Rig r;
    TextureDesc desc;
    desc.width = 64;
    desc.height = 64;
    desc.format = PixelFormat::kRGBA8Unorm;
    desc.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    std::string why;
    auto target = Texture::make(r.gpu, desc, &why);
    CHECK(target != nullptr);
    if (!target) return;
    const Program p{kernels::a730_tri_flat_vs_air, kernels::a730_tri_flat_fs_air, Linkage{}, "a730_tri_flat"};
    auto vsProgram = r.buffer(4ull * p.vs.k.numWords), fsProgram = r.buffer(4ull * p.fs.k.numWords), table = r.buffer(render::kTableBytes);
    memcpy(vsProgram->contents(), p.vs.k.words, 4ull * p.vs.k.numWords);
    memcpy(fsProgram->contents(), p.fs.k.words, 4ull * p.fs.k.numWords);
    RenderPass pass;
    pass.color0 = target.get();
    Draw d;
    d.vertexCount = 3;
    d.viewport = Viewport{0, 0, 64, 64, 0, 1};
    pm4::Stream stream(kChipA730.id);
    gen7::selectThread(stream);   // (as every command buffer begins)
    const bool ok = render::encode(stream, p, pass, d, Bindings{}, Bindings{}, vsProgram->gpuAddress(), fsProgram->gpuAddress(), table->gpuAddress(),
                                   static_cast<uint8_t*>(table->contents()), &why, render::Options{});
    if (!ok) std::printf("       %s\n", why.c_str());
    CHECK(ok);
    if (!ok) return;
    const auto& w = stream.words();
    if (const char* out = std::getenv("HAKIOS_A730_RD")) {
        auto words = [](const Buffer& b) {
            std::vector<uint32_t> v(b.length() / 4);
            memcpy(v.data(), b.contents(), 4 * v.size());
            return v;
        };
        const uint64_t streamAt = 0x7f000000;
        writeRd(out, {{vsProgram->gpuAddress(), words(*vsProgram)}, {fsProgram->gpuAddress(), words(*fsProgram)}, {table->gpuAddress(), words(*table)}, {streamAt, w}},
                streamAt, uint32_t(w.size()));
    }
    // freedreno's values for FD730 (tri.txt): registers that differ from the A6XX path, or exist on the A7XX alone
    struct Want {
        uint32_t reg, value;
        const char* name;
    };
    const Want wants[] = {
        {0x8e07, 0x00000001, "RB_CCU_CNTL (GMEM_FAST_CLEAR_DISABLE)"},
        {0x88e5, 0x80000000, "RB_CCU_CNTL2 (colour offset 1 MiB)"},
        {0x9107, 0x00000000, "PC_RASTER_CNTL"},
        {0x9317, 0x00000000, "PC_RASTER_CNTL_V2"},
        {0x9885, 0x00020000, "PC_TESS_PARAM_SIZE"},
        {0x9886, 0x00002000, "PC_TESS_FACTOR_SIZE"},
        {0xb609, 0x3fe05ff4, "TPL1_BICUBIC_WEIGHTS_TABLE_1"},
        {0x80a1, 0x00000000, "GRAS_BIN_CONTROL"},
        {0x8800, 0x00000000, "RB_BIN_CONTROL"},
        {0x8812, 0x000003ff, "RB_UNKNOWN_8812"},
        {0x8e06, 0x02080000, "RB_UNKNOWN_8E06"},
        {0x8e09, 0x00000004, "RB_UNKNOWN_8E09"},
        {0x8801, 0x00000000, "RB_RENDER_CNTL"},
        {0x8116, 0x00000000, "GRAS_SU_RENDER_CNTL"},
        {0x810b, 0x00000000, "GRAS_LRZ_CNTL2"},
        {0x8113, 0x00000000, "GRAS_LRZ_DEPTH_BUFFER_INFO"},
        {0xa82d, 0x00000000, "SP_VS_VGPR_CONFIG"},
        {0xaa01, 0x00000000, "SP_FS_VGPR_CONFIG"},
        {0xa9aa, 0x00000000, "HLSQ_FS_UNKNOWN_A9AA"},
        {0xa99e, 0x01ff7fc8, "SP_FS_PREFETCH_CNTL"},
        {0xa9c7, 0x00000007, "HLSQ_CONTROL_1_REG"},
        {0xa9ae, 0x00000300, "HLSQ_UNKNOWN_A9AE"},
        {0xaa02, 0x00000000, "SP_PS_ALIASED_COMPONENTS_CONTROL"},
        {0x9104, 0x00ffffff, "VPC_VS_LAYER_CNTL"},
        {0x9307, 0x00000003, "VPC_POLYGON_MODE2"},
        {0x9109, 0x00000000, "VPC_PRIMITIVE_CNTL_0"},
        {0x9809, 0x00000003, "PC_POLYGON_MODE"},
        {0x8871, 0x00000020, "RB_DEPTH_CNTL (Z_CLAMP_ENABLE)"},
        {0x8870, 0x00000001, "RB_DEPTH_PLANE_CNTL (LATE_Z)"},
        {0x8094, 0x00000001, "GRAS_SU_DEPTH_PLANE_CNTL (LATE_Z)"},
    };
    for (const Want& x : wants) {
        bool found = false;
        const uint32_t v = lastWrite(w, x.reg, &found);
        if (!found || v != x.value) std::printf("       %s (0x%04x): %s 0x%08x, freedreno 0x%08x\n", x.name, x.reg, found ? "wrote" : "not written", v, x.value);
        CHECK(found && v == x.value);
    }
    // RB_MRT[0].BUF_INFO: RGBA8 (FMT6_8_8_8_8_UNORM), and LOSSLESSCOMPEN exactly when the target is compressed
    CHECK_EQ(lastWrite(w, 0x8822) & 0xffu, 0x30u);
    CHECK_EQ((lastWrite(w, 0x8822) & 0x800u) != 0, target->compressed());
    // GRAS_CL_CNTL keeps Metal's ZERO_GB_SCALE_Z (freedreno's GL has none) and adds the A7XX's Z_CLAMP_ENABLE
    CHECK_EQ(lastWrite(w, 0x8000) & a6xx::A6XX_GRAS_CL_CNTL_Z_CLAMP_ENABLE, a6xx::A6XX_GRAS_CL_CNTL_Z_CLAMP_ENABLE);
    // no A6XX-only register: HLSQ_UNKNOWN_BE00/01, TPL1_UNKNOWN_B605, the legacy shading rate, VPC_UNKNOWN_9210/11,
    // and the A6XX offsets of the HLSQ registers that moved (HLSQ_VS_CNTL 0xb800, HLSQ_FS_CNTL_0 0xb980)
    for (uint32_t reg : {0xbe00u, 0xbe01u, 0xb605u, 0x8a00u, 0x8a10u, 0x8a20u, 0x8a30u, 0x9210u, 0x9211u, 0xb800u, 0xb980u}) {
        bool found = false;
        lastWrite(w, reg, &found);
        if (found) std::printf("       wrote 0x%04x, which the A7XX does not have at that offset\n", reg);
        CHECK(!found);
    }
    // no instruction preload (ST6_SHADER into SB6_VS_SHADER / SB6_FS_SHADER): the A7XX fetches from OBJ_START
    const uint32_t stMask = a6xx::CP_LOAD_STATE6_0_STATE_TYPE__MASK | a6xx::CP_LOAD_STATE6_0_STATE_BLOCK__MASK;
    CHECK(!hasPacket(w, a6xx::CP_LOAD_STATE6_GEOM, a6xx::loadState6_0(0, a6xx::ST6_SHADER, a6xx::SS6_INDIRECT, a6xx::SB6_VS_SHADER, 0) & stMask, stMask));
    CHECK(!hasPacket(w, a6xx::CP_LOAD_STATE6_FRAG, a6xx::loadState6_0(0, a6xx::ST6_SHADER, a6xx::SS6_INDIRECT, a6xx::SB6_FS_SHADER, 0) & stMask, stMask));
    // and the draw itself, the 3-word auto-indexed form
    CHECK(hasPacket(w, a6xx::CP_DRAW_INDX_OFFSET, a6xx::drawIndxOffset0(a6xx::DI_PT_TRILIST, a6xx::DI_SRC_SEL_AUTO_INDEX, a6xx::IGNORE_VISIBILITY), ~0u));
}

// The A730 fake's draw validation: the probe's three tri_flat shapes (one, pair, a Clear then one) through CommandBuffer::draw
// run clean, three rounds with the queue reopened; then the whole-pass stream of render::encode, submitted by hand, is
// refused when damaged in each way the phone's first hangs were (an A6XX register, an A6XX preload, a VGPR_CONFIG not 0,
// a missing gen7 pass register, the A6XX batch thread) and accepted again afterwards.
TEST(a730_fake_validates_sysmem_draws_and_refuses_a6xx_state) {
    Rig r;
    TextureDesc desc;
    desc.width = 64;
    desc.height = 64;
    desc.format = PixelFormat::kRGBA8Unorm;
    desc.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    std::string why;
    const Program p{kernels::a730_tri_flat_vs_air, kernels::a730_tri_flat_fs_air, Linkage{}, "a730_tri_flat"};
    for (const char* shape : {"one", "pair", "clear"}) {
        for (unsigned round = 0; round < 3; ++round) {
            auto t = Texture::make(r.gpu, desc, &why);
            CHECK(t != nullptr);
            if (!t) return;
            RenderPass pass;
            pass.color0 = t.get();
            if (std::strcmp(shape, "clear") == 0) {
                pass.load = LoadAction::kClear;
                pass.clearColor[3] = 1;
            }
            Draw d;
            d.vertexCount = std::strcmp(shape, "pair") == 0 ? 6 : 3;
            d.viewport = Viewport{0, 0, 64, 64, 0, 1};
            auto cb = r.queue->commandBuffer();
            const bool ok = cb->draw(p, pass, d, Bindings{}, Bindings{}, render::Options{});
            if (!ok) std::printf("       %s: %s\n", shape, cb->error().c_str());
            CHECK(ok);
            finish(cb);
            if (r.fake->stats().faults) std::printf("       fake: %s\n", r.fake->stats().lastFault.c_str());
            r.queue.reset();
            r.queue = CommandQueue::make(r.gpu, &why);
            CHECK(r.queue != nullptr);
            if (!r.queue) return;
        }
    }
    CHECK_EQ(r.fake->stats().draws, 9u);
    CHECK_EQ(r.fake->stats().faults, 0u);

    auto target = Texture::make(r.gpu, desc, &why);
    CHECK(target != nullptr);
    if (!target) return;
    auto vsProgram = r.buffer(4ull * p.vs.k.numWords), fsProgram = r.buffer(4ull * p.fs.k.numWords), table = r.buffer(render::kTableBytes),
         commands = r.buffer(262144);
    memcpy(vsProgram->contents(), p.vs.k.words, 4ull * p.vs.k.numWords);
    memcpy(fsProgram->contents(), p.fs.k.words, 4ull * p.fs.k.numWords);
    RenderPass pass;
    pass.color0 = target.get();
    Draw d;
    d.vertexCount = 3;
    d.viewport = Viewport{0, 0, 64, 64, 0, 1};
    pm4::Stream stream(kChipA730.id);
    gen7::selectThread(stream);   // (as every command buffer begins)
    CHECK(render::encode(stream, p, pass, d, Bindings{}, Bindings{}, vsProgram->gpuAddress(), fsProgram->gpuAddress(), table->gpuAddress(),
                         static_cast<uint8_t*>(table->contents()), &why, render::Options{}));
    auto submit = [&](const std::vector<uint32_t>& words) {
        CHECK(4 * words.size() <= commands->length());
        std::memcpy(commands->contents(), words.data(), 4 * words.size());
        uint32_t fence = 0;
        const int error = r.gpu.submit(0, commands->bo(), 0, uint32_t(words.size()),
                                       {{&vsProgram->bo(), false}, {&fsProgram->bo(), false}, {&table->bo(), true}, {&target->buffer()->bo(), true}}, &fence);
        return error ? error : r.gpu.wait(0, fence, 1000000000);
    };
    const uint32_t faults = r.fake->stats().faults;
    CHECK_EQ(submit(stream.words()), 0);
    CHECK_EQ(r.fake->stats().faults, faults);
    if (r.fake->stats().faults != faults) std::printf("       fake: %s\n", r.fake->stats().lastFault.c_str());
    // 0: HLSQ_FS_CNTL_0 at its A6XX offset 0xb980 (the A7XX's 0xab03); 1: SP_FS_VGPR_CONFIG 1; 2: RB_UNKNOWN_8812 not written
    // (renamed to an unused register); 3: an A6XX-style preload of the VS program before the draw; 4: CP_THREAD_CONTROL the
    // A6XX way (no BR selection); 5: PC_RASTER_CNTL at the A6XX's 0x9980
    const uint32_t fsCntl0 = legacyRegisterOffset(kChipA730, a6xx::REG_A6XX_HLSQ_FS_CNTL_0);
    for (unsigned mutation = 0; mutation < 6; ++mutation) {
        auto words = stream.words();
        bool changed = false;
        for (size_t i = 0; i < words.size() && !changed;) {
            const auto h = pm4::decode(words[i]);
            if (h.kind == pm4::Header::kRegisters && h.count == 1) {
                if (mutation == 0 && h.reg == fsCntl0) { words[i] = pm4::type4(0xb980, 1); changed = true; }
                if (mutation == 1 && h.reg == 0xaa01) { words[i + 1] = 1; changed = true; }
                if (mutation == 2 && h.reg == 0x8812) { words[i] = pm4::type4(0x8813, 1); changed = true; }
                if (mutation == 5 && h.reg == 0x9107) { words[i] = pm4::type4(0x9980, 1); changed = true; }
            }
            if (mutation == 3 && h.kind == pm4::Header::kCommand && h.opcode == a6xx::CP_DRAW_INDX_OFFSET) {
                const uint32_t preload[] = {pm4::type7(a6xx::CP_LOAD_STATE6_GEOM, 3),
                                            a6xx::loadState6_0(0, a6xx::ST6_SHADER, a6xx::SS6_INDIRECT, a6xx::SB6_VS_SHADER, 1),
                                            uint32_t(vsProgram->gpuAddress()), uint32_t(vsProgram->gpuAddress() >> 32)};
                words.insert(words.begin() + i, std::begin(preload), std::end(preload));
                changed = true;
                break;
            }
            if (mutation == 4 && h.kind == pm4::Header::kCommand && h.opcode == 0x17) {
                words[i + 1] = 2;
                changed = true;
            }
            i += h.count + 1;
        }
        CHECK(changed);
        const uint32_t before = r.fake->stats().faults;
        const int error = submit(words);
        if (!error) std::printf("       mutation %u was accepted\n", mutation);
        CHECK(error != 0);
        CHECK(r.fake->stats().faults > before);
        // each refused for its own reason
        const char* const reasons[] = {"wrote 0xb980", "SP_FS_VGPR_CONFIG", "RB_UNKNOWN_8812", "preload of the vertex", "select BR", "wrote 0x9980"};
        const bool named = r.fake->stats().lastFault.find(reasons[mutation]) != std::string::npos;
        if (!named) std::printf("       mutation %u: \"%s\", not \"%s\"\n", mutation, r.fake->stats().lastFault.c_str(), reasons[mutation]);
        CHECK(named);
    }
    const uint32_t drawsBefore = r.fake->stats().draws;
    CHECK_EQ(submit(stream.words()), 0);   // a fault leaves nothing behind for the next submission
    CHECK_EQ(r.fake->stats().draws, drawsBefore + 1);
}

// The probe's own submissions as the phone runs them, through CommandQueue (GPU-PLAN.md section 7, "Next" step 1): the
// fill_id_air control, then tri_flat --scissor-out --trace through CommandBuffer::draw. The draw's whole submission must be
// the A730's: the gen7 batch start (CP_THREAD_CONTROL), the trace's steps, no A6XX-only register. (Its pass streams
// were once built at the default chip, so render::encode's A730 path passed while CommandBuffer::draw sent the A6XX
// path to the phone and hung it.) HAKIOS_A730_SUBMIT_RD=PREFIX also writes PREFIX-air.rd and PREFIX-tri.rd, every buffer
// of each submission, for cffdump.
namespace {
class RecordingTransport : public Transport {
public:
    RecordingTransport(std::unique_ptr<FakeGpu> f) : inner_(std::move(f)) {}
    FakeGpu* fake() { return inner_.get(); }
    std::string path;   // the next submission's .rd ("" for none)
    std::vector<uint32_t> last;   // the last submission's command words
    int call(uint32_t request, void* data, size_t size) override {
        if (request == kGemSubmit) record(*static_cast<MsmGemSubmit*>(data));
        const int e = inner_->call(request, data, size);
        if (e == 0 && request == kGemNew) sizes_[static_cast<MsmGemNew*>(data)->handle] = static_cast<MsmGemNew*>(data)->size;
        if (e == 0 && request == kGemInfo && static_cast<MsmGemInfo*>(data)->info == kInfoGetIova)
            iovas_[static_cast<MsmGemInfo*>(data)->handle] = static_cast<MsmGemInfo*>(data)->value;
        return e;
    }
    void* map(uint32_t handle, uint64_t size) override { return inner_->map(handle, size); }
    void unmap(uint32_t handle, void* address) override { inner_->unmap(handle, address); }
    int64_t nowNs() override { return inner_->nowNs(); }

private:
    void record(const MsmGemSubmit& s) {
        auto* bos = reinterpret_cast<const MsmSubmitBo*>(uintptr_t(s.bos));
        auto* cmd = reinterpret_cast<const MsmSubmitCmd*>(uintptr_t(s.cmds));
        std::vector<std::pair<uint64_t, std::vector<uint32_t>>> buffers;
        for (uint32_t i = 0; i < s.nr_bos; i++) {
            const uint64_t at = iovas_[bos[i].handle], bytes = sizes_[bos[i].handle];
            std::vector<uint8_t> m = inner_->memory(at, bytes);
            std::vector<uint32_t> w(m.size() / 4);
            memcpy(w.data(), m.data(), 4 * w.size());
            if (i == cmd->submit_idx) last.assign(w.begin() + cmd->submit_offset / 4, w.begin() + (cmd->submit_offset + cmd->size) / 4);
            buffers.push_back({at, std::move(w)});
        }
        if (path.empty()) return;
        writeRd(path.c_str(), buffers, iovas_[bos[cmd->submit_idx].handle] + cmd->submit_offset, cmd->size / 4);
        std::printf("       wrote %s: %u buffers, %u command words\n", path.c_str(), s.nr_bos, cmd->size / 4);
        path.clear();
    }
    std::unique_ptr<FakeGpu> inner_;
    std::map<uint32_t, uint64_t> iovas_, sizes_;
};
}  // namespace

// (a test of the direct stream's words: every draw's state written there, whatever mode the suite runs in -- in draw-state
// groups the invalidate is the program config group's, run by the command processor when the pipeline changes, as
// turnip's is; DRAW-STATE-PLAN.md A1)
TEST(a730_repeated_draws_keep_the_invalidate_command) {
    const uint32_t was = render::drawState();
    render::setDrawState(0);
    struct Restore { uint32_t was; ~Restore() { render::setDrawState(was); } } restore{was};
    RecordingTransport* rec = nullptr;
    Gpu gpu([&] {
        auto t = std::make_unique<RecordingTransport>(std::make_unique<FakeGpu>(false, 0, true, kChipA730.id));
        rec = t.get(); return t;
    }());
    std::string why;
    auto queue = CommandQueue::make(gpu, &why);
    TextureDesc desc;
    desc.width = desc.height = 64;
    desc.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    auto t = Texture::make(gpu, desc, &why);
    CHECK(t != nullptr);
    if (!t) return;
    const Program flat{kernels::a730_tri_flat_vs_air, kernels::a730_tri_flat_fs_air, Linkage{}, "flat"};
    RenderPass pass;
    pass.color0 = t.get();
    Draw d;
    d.vertexCount = 3;
    d.viewport = Viewport{0, 0, 64, 64, 0, 1};
    d.scissor = Scissor{0, 0, 64, 64};
    auto cb = queue->commandBuffer();
    // (in sysmem: the draws inline in the submission, where this counts them; a GMEM pass calls them as an IB2)
    cb->setGmem(false);
    for (int draw = 0; draw < 3; draw++) CHECK(cb->draw(flat, pass, d, {}, {}));
    finish(cb);
    unsigned invalidates = 0;
    for (size_t i = 0; i < rec->last.size();) {
        auto h = pm4::decode(rec->last[i]);
        if (h.kind == pm4::Header::kRegisters && h.reg <= 0xab1f && h.reg + h.count > 0xab1f) invalidates++;
        i += h.count + 1;
    }
    CHECK_EQ(invalidates, 4u); // batch start and each draw: repeated values still execute the command
}

// The A730's draws with their state in draw-state groups (DRAW-STATE-PLAN.md A1): a draw then the same draw in one pass,
// the words each adds to the stream with every draw's state there and with it in groups (a measurement, printed), the
// second under a third of its words in full (the pass's own state, some 60 words, is still every draw's: the A730
// deduplicates nothing); both buffers complete with no fault.
TEST(a730_draws_in_draw_state_groups_write_a_fraction_of_their_words) {
    const uint32_t was = render::drawState();
    struct Restore { uint32_t was; ~Restore() { render::setDrawState(was); } } restore{was};
    FakeGpu* fake = nullptr;
    Gpu gpu([&] { auto f = std::make_unique<FakeGpu>(false, 0, true, kChipA730.id); fake = f.get(); return f; }());
    std::string why;
    auto queue = CommandQueue::make(gpu, &why);
    TextureDesc desc;
    desc.width = desc.height = 64;
    desc.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    auto t = Texture::make(gpu, desc, &why);
    CHECK(t != nullptr);
    if (!t) return;
    const Program flat{kernels::a730_tri_flat_vs_air, kernels::a730_tri_flat_fs_air, Linkage{}, "flat"};
    RenderPass pass;
    pass.color0 = t.get();
    Draw d;
    d.vertexCount = 3;
    d.viewport = Viewport{0, 0, 64, 64, 0, 1};
    d.scissor = Scissor{0, 0, 64, 64};
    size_t words[2][2] = {};
    for (uint32_t mode = 0; mode < 2; mode++) {
        render::setDrawState(mode);
        auto cb = queue->commandBuffer();
        cb->setGmem(false);
        const size_t at0 = cb->streamWords();
        CHECK(cb->draw(flat, pass, d, {}, {}));
        const size_t at1 = cb->streamWords();
        CHECK(cb->draw(flat, pass, d, {}, {}));
        words[mode][0] = at1 - at0;
        words[mode][1] = cb->streamWords() - at1;
        finish(cb);
        CHECK(cb->status() == CommandBuffer::kCompleted);
    }
    std::printf("       A730, a draw then the same draw: %zu and %zu words with their state in the stream, %zu and %zu with it in groups\n", words[0][0],
                words[0][1], words[1][0], words[1][1]);
    CHECK(words[1][1] * 3 < words[0][1]);
    CHECK(words[1][1] <= 8u);
    CHECK_EQ(fake->stats().faults, 0u);
}

TEST(a730_probe_submissions_as_rd) {
    const char* env = std::getenv("HAKIOS_A730_SUBMIT_RD");
    const std::string prefix = env != nullptr ? env : "";
    RecordingTransport* rec = nullptr;
    Gpu gpu([&] {
        auto t = std::make_unique<RecordingTransport>(std::make_unique<FakeGpu>(false, 0, true, kChipA730.id));
        rec = t.get();
        return t;
    }());
    std::string why;
    {
        auto queue = CommandQueue::make(gpu, &why);
        CHECK(queue != nullptr);
        auto src = newBuffer(gpu, 8192, &why), dst = newBuffer(gpu, 8192, &why);
        static_cast<uint32_t*>(src->contents())[0] = 0x1234;
        auto cb = queue->commandBuffer();
        const uint32_t groups[3] = {16, 1, 1}, local[3] = {64, 1, 1};
        CHECK(cb->dispatch(kernels::a730_fill_id_air, groups, local, std::vector<Binding>{{dst.get(), 0}, {src.get(), 0}}));
        if (env) rec->path = prefix + "-air.rd";
        cb->commit();
        cb->waitUntilCompleted();
    }
    {
        auto queue = CommandQueue::make(gpu, &why);
        CHECK(queue != nullptr);
        TextureDesc desc;
        desc.format = PixelFormat::kRGBA8Unorm;
        desc.width = 64;
        desc.height = 64;
        desc.usage = kTextureUsageRenderTarget | kTextureUsageRead;
        auto t = Texture::make(gpu, desc, &why);
        CHECK(t != nullptr);
        if (!t) return;
        const Program flat{kernels::a730_tri_flat_vs_air, kernels::a730_tri_flat_fs_air, Linkage{}, "a730_tri_flat"};
        RenderPass pass;
        pass.color0 = t.get();
        Draw d;
        d.vertexStart = 0;
        d.vertexCount = 3;
        d.viewport = Viewport{0, 0, 64, 64, 0, 1};
        d.scissor = Scissor{63, 0, 1, 1};
        render::setA730Trace(t->gpuAddress() + 48 * 4);
        auto cb = queue->commandBuffer();
        cb->setGmem(false);
        const bool ok = cb->draw(flat, pass, d, Bindings{}, Bindings{}, render::Options{});
        if (!ok) std::printf("       %s\n", cb->error().c_str());
        CHECK(ok);
        if (env) rec->path = prefix + "-tri.rd";
        cb->commit();
        cb->waitUntilCompleted();
        CHECK_EQ(cb->status(), CommandBuffer::kCompleted);   // the A730 fake validates the draw too
        if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s\n", cb->error().c_str());
        render::setA730Trace(0);
    }
    const std::vector<uint32_t>& w = rec->last;
    CHECK(!w.empty());
    if (w.empty()) return;
    // the gen7 batch start: CP_THREAD_CONTROL selecting BR, concurrent binning off
    CHECK(hasPacket(w, 0x17, 0x08000001u, ~0u));
    // every trace step of the batch start and the pass begin, as CP_MEM_WRITE of its own number
    for (uint32_t step : {uint32_t(render::kTraceEntry), uint32_t(render::kTraceSetMode), uint32_t(render::kTraceGen7Start), uint32_t(render::kTraceBatchStart),
                          uint32_t(render::kTracePassBegin)}) {
        bool found = false;
        for (size_t i = 0; i < w.size() && !found;) {
            const pm4::Header h = pm4::decode(w[i]);
            found = h.kind == pm4::Header::kCommand && h.opcode == pm4::kMemWrite && h.count == 3 && w[i + 3] == step;
            i += 1 + h.count;
        }
        if (!found) std::printf("       trace step %u not in the draw's submission\n", step);
        CHECK(found);
    }
    // no register the A7XX lacks or has moved (section 6's audit), anywhere in the submission
    for (uint32_t reg : {0xbb08u, 0xbb10u, 0xbb11u, 0xb605u, 0xbe00u, 0xbe01u, 0xbe04u, 0x9980u, 0x9981u, 0x9210u, 0x9211u, 0xb800u, 0xb801u, 0xb802u, 0xb803u,
                         0xb980u, 0xb982u, 0xb986u, 0xb4d1u, 0x8a00u, 0x8a10u, 0x8a20u, 0x8a30u}) {
        bool found = false;
        lastWrite(w, reg, &found);
        if (found) std::printf("       the draw's submission wrote 0x%04x, which the A7XX does not have at that offset\n", reg);
        CHECK(!found);
    }
}

// The FS texture prefetch on the A730 (fd6_program.cc emit_fs_inputs, A7XX): SP_FS_PREFETCH_CMD[i] in the A7XX's own field
// positions with its sampler and texture slots 0, the slots in SP_FS_BINDLESS_PREFETCH_CMD[i]. tri_tex (tri_color's VS,
// tri_tex_fs's one prefetch of texture 0 through sampler 0) draws clean through the fake, and its command decodes as the
// A7XX form; the A6XX form (the slots in the command) is refused.
TEST(a730_fs_prefetch_takes_the_a7xx_command_form) {
    Rig r;
    std::string why;
    TextureDesc td;
    td.width = 64;
    td.height = 64;
    td.format = PixelFormat::kRGBA8Unorm;
    td.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    auto t = Texture::make(r.gpu, td, &why);
    td.width = td.height = 4;
    td.usage = kTextureUsageRead;
    auto tex = Texture::make(r.gpu, td, &why);
    CHECK(t != nullptr && tex != nullptr);
    if (!t || !tex) return;
    Sampler smp;
    CHECK(makeSampler(SamplerDesc{}, &smp, &why));
    const Program p{kernels::a730_tri_color_vs_air, kernels::a730_tri_tex_fs_air, Linkage{}, "a730_tri_tex"};
    CHECK_EQ(p.fs.numSamplerPrefetch, 1u);
    RenderPass pass;
    pass.color0 = t.get();
    Draw d;
    d.vertexCount = 6;
    d.viewport = Viewport{0, 0, 64, 64, 0, 1};
    Bindings fsb;
    fsb.textures = {tex.get()};
    fsb.samplers = {&smp};
    auto cb = r.queue->commandBuffer();
    const bool ok = cb->draw(p, pass, d, Bindings{}, fsb, render::Options{});
    if (!ok) std::printf("       %s\n", cb->error().c_str());
    CHECK(ok);
    finish(cb);
    if (r.fake->stats().faults) std::printf("       fake: %s\n", r.fake->stats().lastFault.c_str());
    CHECK_EQ(r.fake->stats().faults, 0u);
    CHECK_EQ(r.fake->stats().lastDraw.prefetchCount, 1u);
    const uint32_t cmd = r.fake->stats().lastDraw.prefetchCmd[0];
    const SamplerPrefetch& pf = p.fs.prefetch[0];
    CHECK_EQ(cmd, gen7::spFsPrefetchCmd(pf.src, pf.dst, pf.wrmask, pf.half != 0, pf.cmd));
    CHECK_EQ(cmd & (gen7::A7XX_SP_FS_PREFETCH_CMD_SAMP_ID__MASK | gen7::A7XX_SP_FS_PREFETCH_CMD_TEX_ID__MASK), 0u);

    // the same draw's stream with the A6XX command form: refused
    auto vsProgram = r.buffer(4ull * p.vs.k.numWords), fsProgram = r.buffer(4ull * p.fs.k.numWords), table = r.buffer(render::kTableBytes),
         commands = r.buffer(262144);
    memcpy(vsProgram->contents(), p.vs.k.words, 4ull * p.vs.k.numWords);
    memcpy(fsProgram->contents(), p.fs.k.words, 4ull * p.fs.k.numWords);
    pm4::Stream stream(kChipA730.id);
    gen7::selectThread(stream);   // (as every command buffer begins)
    CHECK(render::encode(stream, p, pass, d, Bindings{}, fsb, vsProgram->gpuAddress(), fsProgram->gpuAddress(), table->gpuAddress(),
                         static_cast<uint8_t*>(table->contents()), &why, render::Options{}));
    auto submit = [&](const std::vector<uint32_t>& words) {
        std::memcpy(commands->contents(), words.data(), 4 * words.size());
        uint32_t fence = 0;
        const int error = r.gpu.submit(0, commands->bo(), 0, uint32_t(words.size()),
                                       {{&vsProgram->bo(), false}, {&fsProgram->bo(), false}, {&table->bo(), true}, {&t->buffer()->bo(), true},
                                        {&tex->buffer()->bo(), false}},
                                       &fence);
        return error ? error : r.gpu.wait(0, fence, 1000000000);
    };
    CHECK_EQ(submit(stream.words()), 0);
    auto words = stream.words();
    bool changed = false;
    for (size_t i = 0; i < words.size() && !changed;) {
        const auto h = pm4::decode(words[i]);
        if (h.kind == pm4::Header::kRegisters && h.reg == a6xx::REG_A6XX_SP_FS_PREFETCH_CNTL && h.count == 2) {
            words[i + 2] = a6xx::spFsPrefetchCmd(pf.src, pf.sampId, pf.texId, pf.dst, pf.wrmask, pf.half != 0, pf.cmd);
            changed = true;
        }
        i += h.count + 1;
    }
    CHECK(changed);
    const uint32_t before = r.fake->stats().faults;
    CHECK(submit(words) != 0);
    CHECK(r.fake->stats().faults > before);
    CHECK(r.fake->stats().lastFault.find("SP_FS_PREFETCH_CMD") != std::string::npos);
    CHECK_EQ(submit(stream.words()), 0);
}

// Depth and stencil attachments on the A730 (tu6_emit_zs / fd6 emit_zs, A7XX): RB_DEPTH_BUFFER_INFO and RB_STENCIL_INFO name
// their tile mode, TILE6_3 (0x60 and 0xc); the rest is the A6XX's. A depth Clear, a draw under Less + write, a stencil Clear
// and a stencil test, and a pass that only clears the depth run clean through the fake; the planes without the tile mode
// are refused.
TEST(a730_depth_and_stencil_attachments_name_their_tile_mode) {
    Rig r;
    std::string why;
    TextureDesc cd;
    cd.width = cd.height = 64;
    cd.format = PixelFormat::kRGBA8Unorm;
    cd.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    auto t = Texture::make(r.gpu, cd, &why);
    TextureDesc dd = cd;
    dd.format = PixelFormat::kDepth32FloatStencil8;
    dd.usage = kTextureUsageRenderTarget;
    auto ds = Texture::make(r.gpu, dd, &why);
    CHECK(t != nullptr && ds != nullptr);
    if (!t || !ds) return;
    const Program p{kernels::a730_tri_flat_vs_air, kernels::a730_tri_flat_fs_air, Linkage{}, "a730_tri_flat"};
    RenderPass pass;
    pass.color0 = t.get();
    pass.depth = ds.get();
    pass.depthLoad = LoadAction::kClear;
    pass.clearDepth = 1.0;
    pass.stencil = ds.get();
    pass.stencilLoad = LoadAction::kClear;
    pass.clearStencil = 0x5a;
    Draw d;
    d.vertexCount = 6;
    d.viewport = Viewport{0, 0, 64, 64, 0, 1};
    d.depth = DepthState{1, true};   // Less, write
    d.stencil.enabled = true;
    d.stencil.front = StencilFace{3, 0, 0, 2, 0xff, 0x0f};
    d.stencil.back = d.stencil.front;
    d.stencil.frontReference = d.stencil.backReference = 7;
    auto cb = r.queue->commandBuffer();
    // (in sysmem: what this names is the attachments' tile mode in memory and the 2D engine's clears of them; a GMEM plan
    // keeps a depth and stencil it neither loads nor stores in the bins, cleared there)
    render::Options sysmem;
    sysmem.gmem = false;
    const bool ok = cb->draw(p, pass, d, Bindings{}, Bindings{}, sysmem);
    if (!ok) std::printf("       %s\n", cb->error().c_str());
    CHECK(ok);
    finish(cb);
    if (r.fake->stats().faults) std::printf("       fake: %s\n", r.fake->stats().lastFault.c_str());
    CHECK_EQ(r.fake->stats().faults, 0u);
    CHECK_EQ(r.fake->stats().lastDraw.depthBase, ds->gpuAddress());
    CHECK_EQ(r.fake->stats().tiledFills, 2u);   // the depth Clear and the stencil Clear
    // a pass that only clears the depth
    RenderPass depthOnly = pass;
    depthOnly.load = LoadAction::kLoad;
    depthOnly.stencil = nullptr;
    auto c = r.queue->commandBuffer();
    CHECK(c->clear(depthOnly));
    finish(c);
    CHECK_EQ(r.fake->stats().tiledFills, 3u);
    CHECK_EQ(r.fake->stats().faults, 0u);

    // the stream: the tile modes, and each one cleared is refused
    auto vsProgram = r.buffer(4ull * p.vs.k.numWords), fsProgram = r.buffer(4ull * p.fs.k.numWords), table = r.buffer(render::kTableBytes),
         commands = r.buffer(262144);
    memcpy(vsProgram->contents(), p.vs.k.words, 4ull * p.vs.k.numWords);
    memcpy(fsProgram->contents(), p.fs.k.words, 4ull * p.fs.k.numWords);
    pm4::Stream stream(kChipA730.id);
    gen7::selectThread(stream);   // (as every command buffer begins)
    CHECK(render::encode(stream, p, pass, d, Bindings{}, Bindings{}, vsProgram->gpuAddress(), fsProgram->gpuAddress(), table->gpuAddress(),
                         static_cast<uint8_t*>(table->contents()), &why, render::Options{}));
    CHECK_EQ(lastWrite(stream.words(), 0x8872), 0x64u);   // DEPTH6_32 | TILEMODE(TILE6_3)
    CHECK_EQ(lastWrite(stream.words(), 0x8881), 0x0du);   // SEPARATE_STENCIL | TILEMODE(TILE6_3)
    auto submit = [&](const std::vector<uint32_t>& words) {
        std::memcpy(commands->contents(), words.data(), 4 * words.size());
        uint32_t fence = 0;
        const int error = r.gpu.submit(0, commands->bo(), 0, uint32_t(words.size()),
                                       {{&vsProgram->bo(), false}, {&fsProgram->bo(), false}, {&table->bo(), true}, {&t->buffer()->bo(), true},
                                        {&ds->buffer()->bo(), true}},
                                       &fence);
        return error ? error : r.gpu.wait(0, fence, 1000000000);
    };
    CHECK_EQ(submit(stream.words()), 0);
    for (uint32_t which : {0x8872u, 0x8881u}) {
        auto words = stream.words();
        bool changed = false;
        for (size_t i = 0; i < words.size();) {
            const auto h = pm4::decode(words[i]);
            if (h.kind == pm4::Header::kRegisters && h.reg == which && h.count >= 1 && (words[i + 1] & (which == 0x8872 ? 0x60u : 0xcu)) != 0) {
                words[i + 1] &= which == 0x8872 ? ~0x60u : ~0xcu;
                changed = true;
            }
            i += h.count + 1;
        }
        CHECK(changed);
        const uint32_t before = r.fake->stats().faults;
        CHECK(submit(words) != 0);
        CHECK(r.fake->stats().faults > before);
        CHECK(r.fake->stats().lastFault.find("TILEMODE") != std::string::npos);
    }
    CHECK_EQ(submit(stream.words()), 0);
}

// Indirect draws and occlusion queries on the A730: CP_DRAW_INDIRECT_MULTI as on the A6XX (turnip's A7XX form is the same
// packet); the sample count by RB_SAMPLE_COUNT_ADDR and ZPASS_DONE, each followed by CCU_CLEAN_DEPTH (the A730 is A7XX
// gen1: no CP_EVENT_WRITE7 sample-count write). The fake reads the indirect arguments when the draw runs and counts the
// draw's samples into the query's word.
TEST(a730_indirect_draws_and_occlusion_queries) {
    Rig r;
    std::string why;
    TextureDesc cd;
    cd.width = cd.height = 64;
    cd.format = PixelFormat::kRGBA8Unorm;
    cd.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    auto t = Texture::make(r.gpu, cd, &why);
    CHECK(t != nullptr);
    if (!t) return;
    const Program p{kernels::a730_tri_flat_vs_air, kernels::a730_tri_flat_fs_air, Linkage{}, "a730_tri_flat"};
    RenderPass pass;
    pass.color0 = t.get();
    auto args = r.buffer(64), vis = r.buffer(64);
    auto* w = static_cast<uint32_t*>(args->contents());
    w[1] = 3;
    w[2] = 1;
    w[3] = 0;
    w[4] = 0;
    Draw d;
    d.vertexCount = 3;
    d.viewport = Viewport{0, 0, 64, 64, 0, 1};
    Draw ind = d;
    ind.indirect = args.get();
    ind.indirectOffset = 4;
    auto cb = r.queue->commandBuffer();
    const bool ok = cb->draw(p, pass, ind, Bindings{}, Bindings{}, render::Options{});
    if (!ok) std::printf("       %s\n", cb->error().c_str());
    CHECK(ok);
    w[1] = 6;
    w[2] = 2;
    w[3] = 9;
    finish(cb);
    if (r.fake->stats().faults) std::printf("       fake: %s\n", r.fake->stats().lastFault.c_str());
    CHECK_EQ(r.fake->stats().lastDraw.numIndices, 6u);
    CHECK_EQ(r.fake->stats().lastDraw.numInstances, 2u);
    CHECK_EQ(r.fake->stats().lastDraw.vertexIndexOffset, 9u);
    auto* q = static_cast<uint64_t*>(vis->contents());
    for (int i = 0; i < 8; i++) q[i] = 0xdeadbeefcafef00dull;
    auto counted = [&](uint32_t vertices, bool reset) {
        Draw c = d;
        c.vertexCount = vertices;
        c.visibility = vis.get();
        c.visibilityMode = 2;
        c.visibilityOffset = 16;
        c.visibilityReset = reset;
        auto b = r.queue->commandBuffer();
        CHECK(b->draw(p, pass, c, Bindings{}, Bindings{}, render::Options{}));
        finish(b);
        if (r.fake->stats().faults) std::printf("       fake: %s\n", r.fake->stats().lastFault.c_str());
        return q[2];
    };
    CHECK_EQ(counted(6, true), uint64_t(6));
    CHECK_EQ(counted(3, false), uint64_t(9));
    CHECK_EQ(q[1], 0xdeadbeefcafef00dull);
    CHECK_EQ(q[3], 0xdeadbeefcafef00dull);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// A device buffer in the vertex stage on the A730 (tri_dpos: the pair's positions by ldib through IBO 0): the compiler
// made the IBO bindless set 0's descriptor 0 (`.base0`), and the draw points SP_BINDLESS_BASE[0] (0xab0a) at its 3D IBO
// table with 64-byte descriptors, marks SP_VS_CONFIG BINDLESS_IBO, invalidates GFX_BINDLESS and prefetches SB6_IBO from
// set 0 (fd6_build_bindless_state<A7XX>). The fake takes that, and refuses the A6XX's SP_IBO load from memory.
TEST(a730_vertex_stage_ibos_are_bindless_set_0) {
    Rig r;
    std::string why;
    TextureDesc cd;
    cd.width = cd.height = 64;
    cd.format = PixelFormat::kRGBA8Unorm;
    cd.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    auto t = Texture::make(r.gpu, cd, &why);
    CHECK(t != nullptr);
    if (!t) return;
    const float xy[6][2] = {{-1, -1}, {1, -1}, {-1, 1}, {1, -1}, {1, 1}, {-1, 1}};
    auto pos = r.buffer(sizeof xy);
    memcpy(pos->contents(), xy, sizeof xy);
    const Program p{kernels::a730_tri_dpos_vs_air, kernels::a730_tri_flat_fs_air, Linkage{}, "a730_tri_dpos"};
    CHECK_EQ(p.vs.k.numSsbos, 1u);
    RenderPass pass;
    pass.color0 = t.get();
    Draw d;
    d.vertexCount = 6;
    d.viewport = Viewport{0, 0, 64, 64, 0, 1};
    Bindings vsb;
    vsb.buffers = {Binding{pos.get(), 0}};
    auto cb = r.queue->commandBuffer();
    const bool ok = cb->draw(p, pass, d, vsb, Bindings{}, render::Options{});
    if (!ok) std::printf("       %s\n", cb->error().c_str());
    CHECK(ok);
    finish(cb);
    if (r.fake->stats().faults) std::printf("       fake: %s\n", r.fake->stats().lastFault.c_str());
    CHECK_EQ(r.fake->stats().faults, 0u);
    CHECK_EQ(r.fake->stats().lastDraw.gfxIbos, 1u);

    auto vsProgram = r.buffer(4ull * p.vs.k.numWords), fsProgram = r.buffer(4ull * p.fs.k.numWords), table = r.buffer(render::kTableBytes),
         commands = r.buffer(262144);
    memcpy(vsProgram->contents(), p.vs.k.words, 4ull * p.vs.k.numWords);
    memcpy(fsProgram->contents(), p.fs.k.words, 4ull * p.fs.k.numWords);
    pm4::Stream stream(kChipA730.id);
    gen7::selectThread(stream);   // (as every command buffer begins)
    CHECK(render::encode(stream, p, pass, d, vsb, Bindings{}, vsProgram->gpuAddress(), fsProgram->gpuAddress(), table->gpuAddress(),
                         static_cast<uint8_t*>(table->contents()), &why, render::Options{}));
    const auto& w = stream.words();
    CHECK_EQ(lastWrite(w, gen7::REG_A7XX_SP_BINDLESS_BASE), uint32_t(table->gpuAddress() + render::kTableVsAt) | 3u);
    CHECK((lastWrite(w, legacyRegisterOffset(kChipA730, a6xx::REG_A6XX_SP_VS_CONFIG)) & a6xx::A6XX_SP_VS_CONFIG_BINDLESS_IBO) != 0);
    CHECK((lastWrite(w, legacyRegisterOffset(kChipA730, a6xx::REG_A6XX_HLSQ_INVALIDATE_CMD)) & gen7::A7XX_HLSQ_INVALIDATE_CMD_GFX_BINDLESS__MASK) ==
          gen7::A7XX_HLSQ_INVALIDATE_CMD_GFX_BINDLESS__MASK);
    CHECK(hasPacket(w, a6xx::CP_LOAD_STATE6, a6xx::loadState6_0(0, a6xx::ST6_SHADER, a6xx::SS6_BINDLESS, a6xx::SB6_IBO, 1), ~0u));
    auto submit = [&](const std::vector<uint32_t>& words) {
        std::memcpy(commands->contents(), words.data(), 4 * words.size());
        uint32_t fence = 0;
        const int error = r.gpu.submit(0, commands->bo(), 0, uint32_t(words.size()),
                                       {{&vsProgram->bo(), false}, {&fsProgram->bo(), false}, {&table->bo(), true}, {&t->buffer()->bo(), true},
                                        {&pos->bo(), false}},
                                       &fence);
        return error ? error : r.gpu.wait(0, fence, 1000000000);
    };
    CHECK_EQ(submit(w), 0);
    // the A6XX's load (SS6_INDIRECT from the table) in its place: refused
    auto bad = w;
    bool changed = false;
    for (size_t i = 0; i < bad.size() && !changed;) {
        const auto h = pm4::decode(bad[i]);
        if (h.kind == pm4::Header::kCommand && h.opcode == a6xx::CP_LOAD_STATE6 && bad[i + 1] == a6xx::loadState6_0(0, a6xx::ST6_SHADER, a6xx::SS6_BINDLESS, a6xx::SB6_IBO, 1)) {
            const uint64_t from = table->gpuAddress() + render::kTableVsAt;
            bad[i + 1] = a6xx::loadState6_0(0, a6xx::ST6_SHADER, a6xx::SS6_INDIRECT, a6xx::SB6_IBO, 1);
            bad[i + 2] = uint32_t(from);
            bad[i + 3] = uint32_t(from >> 32);
            changed = true;
        }
        i += h.count + 1;
    }
    CHECK(changed);
    const uint32_t before = r.fake->stats().faults;
    CHECK(submit(bad) != 0);
    CHECK(r.fake->stats().faults > before);
    CHECK(r.fake->stats().lastFault.find("SB6_IBO") != std::string::npos);
    CHECK_EQ(submit(w), 0);
}

TEST(a730_legacy_offset_table_matches_linear_scan) {
    pm4::Stream a730Stream(kChipA730.id);
    pm4::Stream a635Stream(kChipA635.id);
    auto referenceOffset = [](uint32_t legacy) -> uint32_t {
        uint32_t result = legacyRegisterOffset(kChipA730, legacy);
        if (result == kRegisterAbsent) {
            for (const auto& a : gen7::kSharedArrays) {
                if (legacy >= a.first && legacy <= a.last) result = legacy;
            }
        }
        return result;
    };

    for (uint32_t legacy = 0; legacy < gen7::kLegacyRegisterCount; ++legacy) {
        const uint32_t expected = referenceOffset(legacy);
        const uint16_t entry = gen7::kLegacyRegisterOffsets[legacy];
        if (expected == kRegisterAbsent) {
            CHECK_EQ(entry, gen7::kLegacyRegisterAbsent);
        } else {
            CHECK_EQ(uint32_t(entry), expected);
            CHECK_EQ(gen7::offset(a730Stream, legacy), expected);
        }
        CHECK_EQ(gen7::offset(a635Stream, legacy), legacy);
    }

    // All 11 registers below 0x8000 must map identically to themselves on A730.
    for (uint32_t reg : {0x0883u, 0x0c02u, 0x0c03u, 0x0c06u, 0x0c10u, 0x0c30u, 0x0c32u, 0x0c34u, 0x0c36u, 0x0e12u, 0x0e19u}) {
        CHECK_EQ(gen7::offset(a730Stream, reg), reg);
    }
    // Moved A7xx registers.
    CHECK_EQ(gen7::offset(a730Stream, 0xb980u), 0xa9c6u);
    CHECK_EQ(gen7::offset(a730Stream, 0xbb08u), 0xab1fu);
    CHECK_EQ(gen7::offset(a730Stream, 0x9980u), 0x9107u);
    // Absent A6xx-only registers (including 0x9107 = VPC_UNKNOWN_9107).
    for (uint32_t reg : {0xbe00u, 0xb997u, 0x9107u}) {
        CHECK_EQ(gen7::kLegacyRegisterOffsets[reg], gen7::kLegacyRegisterAbsent);
    }
    // Interior elements of shared arrays.
    for (uint32_t reg : {0x8015u, 0xa014u, 0xa990u}) {
        CHECK_EQ(gen7::offset(a730Stream, reg), reg);
    }
}

// A730 GMEM (UI-PERF-PLAN.md task 7), against freedreno's FD730 GMEM stream under the drm-shim
// (device-info/2026-11-28-a730-gmem): the fake rasterizes nothing, so a target whose every pixel is its own coordinates
// comes back unchanged only if every tile was loaded and stored at the right rows and place in GMEM (GMEM starts each tile
// as 0xcd); the fake checks the A7XX's tile state on the way -- RB_CCU_CNTL2's GMEM split, RB_UNKNOWN_8812/8E06 0, the bin
// control without BUFFERS_LOCATION, RB_BLIT_CLEAR_MODE GMEM, the binning pass's BINNING.
namespace {
void a730FillCoords(Texture& t) {
    auto* p = static_cast<uint8_t*>(t.contents());
    for (uint32_t y = 0; y < t.height(); y++) {
        for (uint32_t x = 0; x < t.width(); x++) {
            const uint32_t v = y << 16 | x;
            std::memcpy(p + y * t.bytesPerRow() + x * 4, &v, 4);
        }
    }
}
uint32_t a730CoordsWrong(const Texture& t) {
    const auto* p = static_cast<const uint8_t*>(t.contents());
    uint32_t wrong = 0;
    for (uint32_t y = 0; y < t.height(); y++) {
        for (uint32_t x = 0; x < t.width(); x++) {
            const uint32_t v = y << 16 | x;
            wrong += std::memcmp(p + y * t.bytesPerRow() + x * 4, &v, 4) != 0;
        }
    }
    return wrong;
}
std::shared_ptr<Texture> a730Target(Gpu& gpu, uint32_t w, uint32_t h) {
    TextureDesc desc;
    desc.width = w;
    desc.height = h;
    desc.format = PixelFormat::kBGRA8Unorm;
    desc.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    std::string why;
    auto t = Texture::make(gpu, desc, &why);
    CHECK(t != nullptr);
    return t;
}
std::shared_ptr<Texture> a730Target(Rig& r, uint32_t w, uint32_t h) {
    return a730Target(r.gpu, w, h);
}
Draw a730Whole(uint32_t w, uint32_t h) {
    Draw d;
    d.vertexCount = 3;
    d.viewport = Viewport{0, 0, double(w), double(h), 0, 1};
    return d;
}
}  // namespace

// the A730's bins: 64 x 32 aligned, up to 1728 wide, as tall as GMEM below its colour cache (0x1f8000) holds
TEST(a730_gmem_plan_takes_the_a730s_gmem_and_tile_alignment) {
    Rig r;
    auto t = a730Target(r, 1440, 3216);
    if (!t) return;
    RenderPass a;
    a.color0 = t.get();
    render::GmemPlan p;
    std::string why;
    CHECK(render::gmemPlan(a, &p, &why, ~0u, kChipA730.id));
    CHECK_EQ(p.chipId, kChipA730.id);
    CHECK_EQ(p.cols, 1u);
    CHECK_EQ(p.binW, 1472u);   // 1440 up to 64
    CHECK_EQ(p.binH % 32, 0u);
    CHECK(uint64_t(p.binW) * p.binH * 4 <= gmemCcuColorOffset(kChipA730));
    CHECK(p.rows * p.binH >= 3216u);
    // (the A635's plan of the same pass is smaller bins in its 512 KiB)
    render::GmemPlan q;
    CHECK(render::gmemPlan(a, &q, &why));
    CHECK(q.tiles() > p.tiles());
}

TEST(a730_gmem_pass_loads_and_stores_every_tile_in_place) {
    for (const auto& [w, h] : {std::pair<uint32_t, uint32_t>{64, 64}, {1440, 3216}, {100, 37}}) {
        Rig r;
        auto t = a730Target(r, w, h);
        if (!t) return;
        a730FillCoords(*t);
        RenderPass a;
        a.color0 = t.get();
        render::GmemPlan p;
        CHECK(render::gmemPlan(a, &p, nullptr, ~0u, kChipA730.id));
        const Program flat{kernels::a730_tri_flat_vs_air, kernels::a730_tri_flat_fs_air, Linkage{}, "flat"};
        auto cb = r.queue->commandBuffer();
        CHECK(cb->draw(flat, a, a730Whole(w, h), {}, {}));
        CHECK(cb->draw(flat, a, a730Whole(w, h), {}, {}));
        finish(cb);
        const auto s = r.fake->stats();
        CHECK_EQ(s.faults, 0u);
        if (s.faults) std::printf("       %s\n", s.lastFault.c_str());
        CHECK_EQ(a730CoordsWrong(*t), 0u);
        CHECK_EQ(cb->counts().gmemPasses, 1u);
        CHECK_EQ(s.tiles, p.tiles());
        CHECK(s.tileLoads == p.tiles() && s.tileStores == p.tiles());
        CHECK_EQ(s.draws, 2 * p.tiles());
        CHECK_EQ(s.storedPixels, uint64_t((w + 15) / 16 * 16) * ((h + 3) / 4 * 4));
    }
}

// A fetching tile on the A730 reads GMEM through the texture unit, behind the colour CCU its load went through: every
// tile flushes the CCU after its load blit and waits for the flush before the invalidate and the draws (the phone's
// probe gmem_fetch_map: without it the first tile's last 96 of 608 rows read garbage -- Control Center's dark box).
// gmemFetchCcuFlush off takes the wait away, as the probe's reproduction does.
TEST(a730_fetching_tiles_flush_the_ccu_after_their_loads) {
    Rig r;
    auto t = a730Target(r, 828, 1792);
    if (!t) return;
    RenderPass a;
    a.color0 = t.get();
    render::GmemPlan p;
    CHECK(render::gmemPlan(a, &p, nullptr, ~0u, kChipA730.id));
    size_t flushes[2] = {};
    for (const bool reproduce : {false, true}) {
        pm4::Stream s(kChipA730.id);
        render::Options o;
        o.gmemFetchCcuFlush = !reproduce;
        render::encodeGmem(s, a, p, {{0x100000, 4}}, 0x200000, o, 1, 1, true);
        // per tile, from its CP_SET_MARKER RM6_BIN_RENDER_START: the load BLIT, then CCU_CLEAN_COLOR with a value and a
        // CP_WAIT_REG_MEM on it, then CACHE_INVALIDATE7, then the draws' IB
        enum Step { kStart, kLoaded, kFlushed, kWaited, kInvalidated, kDrawn };
        std::vector<Step> tiles;
        const auto& w = s.words();
        for (size_t i = 0; i < w.size();) {
            const auto h = pm4::decode(w[i]);
            if (h.kind == pm4::Header::kCommand) {
                const uint32_t w0 = h.count ? w[i + 1] : 0;
                if (h.opcode == a6xx::CP_SET_MARKER && (w0 & 0xf) == a6xx::RM6_BIN_RENDER_START) tiles.push_back(kStart);
                else if (!tiles.empty() && h.opcode == gen7::CP_EVENT_WRITE7) {
                    Step& st = tiles.back();
                    const uint32_t e = w0 & 0xff;
                    if (e == a6xx::BLIT && st == kStart) st = kLoaded;
                    else if (e == gen7::CCU_CLEAN_COLOR && (w0 & gen7::CP_EVENT_WRITE7_0_WRITE_ENABLED) && st == kLoaded) st = kFlushed;
                    else if (e == gen7::CACHE_INVALIDATE7 && (st == kWaited || (reproduce && st == kLoaded))) st = kInvalidated;
                } else if (!tiles.empty() && h.opcode == a6xx::CP_WAIT_REG_MEM && tiles.back() == kFlushed) tiles.back() = kWaited;
                else if (!tiles.empty() && h.opcode == a6xx::CP_INDIRECT_BUFFER && tiles.back() == kInvalidated) tiles.back() = kDrawn;
            }
            i += h.count + 1;
        }
        CHECK_EQ(tiles.size(), size_t(p.tiles()));
        for (size_t k = 0; k < tiles.size(); k++) CHECK_EQ(int(tiles[k]), int(kDrawn));
        for (size_t i = 0; i < w.size();) {
            const auto h = pm4::decode(w[i]);
            if (h.kind == pm4::Header::kCommand && h.opcode == gen7::CP_EVENT_WRITE7 && (w[i + 1] & 0xff) == gen7::CCU_CLEAN_COLOR) flushes[reproduce]++;
            i += h.count + 1;
        }
    }
    // (one flush a tile more than the reproduction, whose tiles go from the load straight to the invalidate)
    CHECK_EQ(flushes[0] - flushes[1], size_t(p.tiles()));
}

// ...and its blit cache cleaned before that: the A7XX's event blits (the loads and clears) reach the texture unit only after
// CCU_RESOLVE_CLEAN (turnip's TU_CMD_FLAG_BLIT_CACHE_CLEAN), one a fetching tile, before its CCU flush
TEST(a730_fetching_tiles_clean_the_blit_cache_before_their_ccu_flush) {
    Rig r;
    auto t = a730Target(r, 828, 1792);
    if (!t) return;
    RenderPass a;
    a.color0 = t.get();
    render::GmemPlan p;
    CHECK(render::gmemPlan(a, &p, nullptr, ~0u, kChipA730.id));
    size_t cleans[2] = {}, ordered = 0;
    for (const bool off : {false, true}) {
        pm4::Stream s(kChipA730.id);
        render::Options o;
        o.gmemFetchBlitClean = !off;
        render::encodeGmem(s, a, p, {{0x100000, 4}}, 0x200000, o, 1, 1, true);
        bool cleaned = false;
        const auto& w = s.words();
        for (size_t i = 0; i < w.size();) {
            const auto h = pm4::decode(w[i]);
            if (h.kind == pm4::Header::kCommand && h.opcode == a6xx::CP_SET_MARKER && (w[i + 1] & 0xf) == a6xx::RM6_BIN_RENDER_START) cleaned = false;
            if (h.kind == pm4::Header::kCommand && h.opcode == gen7::CP_EVENT_WRITE7) {
                const uint32_t e = w[i + 1] & 0xff;
                const bool write = (w[i + 1] & gen7::CP_EVENT_WRITE7_0_WRITE_ENABLED) != 0;
                if (e == gen7::CCU_RESOLVE_CLEAN && !write) {
                    cleans[off]++;
                    cleaned = true;
                }
                if (e == gen7::CCU_CLEAN_COLOR && write && cleaned && !off) ordered++;
            }
            i += h.count + 1;
        }
    }
    CHECK_EQ(cleans[0] - cleans[1], size_t(p.tiles()));
    CHECK_EQ(ordered, size_t(p.tiles()));
}

// The tiles' depth and stencil clears are depth clears to the A7XX: RB_BLIT_INFO's DEPTH, the mask 0x1 (gallium's
// emit_subpass_clears, whose RB_CCU_CNTL ours is), after the tile setup has named the buffers (emitZs).
TEST(a730_tiles_clear_their_depth_and_stencil_as_depth) {
    Rig r;
    auto t = a730Target(r, 828, 1792);
    TextureDesc dd;
    dd.width = 828;
    dd.height = 1792;
    dd.format = PixelFormat::kDepth32FloatStencil8;
    dd.usage = kTextureUsageRenderTarget;
    std::string why;
    auto ds = Texture::make(r.gpu, dd, &why);
    CHECK(t != nullptr && ds != nullptr);
    if (!t || !ds) return;
    RenderPass a;
    a.color0 = t.get();
    a.depth = ds.get();
    a.depthLoad = LoadAction::kClear;
    a.clearDepth = 1.0;
    a.stencil = ds.get();
    a.stencilLoad = LoadAction::kClear;
    a.clearStencil = 0x5a;
    render::GmemPlan p;
    CHECK(render::gmemPlan(a, &p, &why, ~0u, kChipA730.id));
    if (!why.empty()) std::printf("       %s\n", why.c_str());
    pm4::Stream s(kChipA730.id);
    render::Options o;
    const uint32_t clear = 1u << render::kGmemClearDepthBit | 1u << render::kGmemClearStencilBit;
    render::encodeGmem(s, a, p, {{0x100000, 4}}, 0x200000, o, 1, 1, false, clear);
    const uint32_t dstInfo = legacyRegisterOffset(kChipA730, a6xx::REG_A6XX_RB_BLIT_DST_INFO);
    const uint32_t blitInfo = legacyRegisterOffset(kChipA730, a6xx::REG_A6XX_RB_BLIT_INFO);
    uint32_t fmt = ~0u;
    size_t depthClears = 0, stencilClears = 0, wrong = 0;
    const auto& w = s.words();
    for (size_t i = 0; i < w.size();) {
        const auto h = pm4::decode(w[i]);
        for (uint32_t k = 0; h.kind == pm4::Header::kRegisters && k < h.count; k++) {
            const uint32_t v = w[i + 1 + k];
            if (h.reg + k == dstInfo) fmt = (v & a6xx::A6XX_RB_BLIT_DST_INFO_COLOR_FORMAT__MASK) >> a6xx::A6XX_RB_BLIT_DST_INFO_COLOR_FORMAT__SHIFT;
            if (h.reg + k == blitInfo && (v & a6xx::A6XX_RB_BLIT_INFO_TYPE__MASK) == a6xx::BLIT_EVENT_CLEAR &&
                (fmt == a6xx::FMT6_32_FLOAT || fmt == a6xx::FMT6_8_UINT)) {
                (fmt == a6xx::FMT6_32_FLOAT ? depthClears : stencilClears)++;
                if (!(v & a6xx::A6XX_RB_BLIT_INFO_DEPTH) || ((v & a6xx::A6XX_RB_BLIT_INFO_CLEAR_MASK__MASK) >> a6xx::A6XX_RB_BLIT_INFO_CLEAR_MASK__SHIFT) != 1) wrong++;
            }
        }
        i += h.count + 1;
    }
    CHECK_EQ(depthClears, size_t(p.tiles()));
    CHECK_EQ(stencilClears, size_t(p.tiles()));
    CHECK_EQ(wrong, size_t(0));
}

// A fetching draw in a tile on the A730 has the CCU colour clean, the invalidate and the wait before it even when the
// draw before it fetched too (fd6_draw.cc's a730 rule: the raster ordering alone left CoreAnimation's blur half-drawn);
// fbReadEveryDrawA7xx off: fbReadOrdered's rule, nothing before a fetch that follows a fetch
TEST(a730_every_fetching_draw_in_a_tile_cleans_the_ccu_first) {
    Rig r;
    auto t = a730Target(r, 64, 64);
    if (!t) return;
    RenderPass a;
    a.color0 = t.get();
    a.load = LoadAction::kLoad;
    render::GmemPlan plan;
    std::string why;
    CHECK(render::gmemPlan(a, &plan, &why, ~0u, kChipA730.id));
    const Program fb{kernels::a730_tri_flat_vs_air, kernels::a730_tri_fb_fs_air, Linkage{}, "fb"};
    CHECK(fb.fs.fbRead);
    auto vs = newBuffer(r.gpu, 4ull * fb.vs.k.numWords, &why);
    auto fs = newBuffer(r.gpu, 4ull * fb.fs.k.numWords, &why);
    auto table = newBuffer(r.gpu, render::kTableBytes, &why);
    CHECK(vs && fs && table);
    if (!vs || !fs || !table) return;
    for (const bool every : {true, false}) {
        pm4::Stream s(kChipA730.id);
        render::Options o;
        o.fbReadEveryDrawA7xx = every;
        CHECK(render::encodeInPass(s, fb, a, a730Whole(64, 64), {}, {}, vs->gpuAddress(), fs->gpuAddress(), table->gpuAddress(),
                                   static_cast<uint8_t*>(table->contents()), &why, o, &plan, true));
        size_t cleans = 0, invalidates = 0;
        const auto& w = s.words();
        for (size_t i = 0; i < w.size();) {
            const auto h = pm4::decode(w[i]);
            if (h.kind == pm4::Header::kCommand && h.opcode == gen7::CP_EVENT_WRITE7) {
                const uint32_t e = w[i + 1] & 0xff;
                if (e == gen7::CCU_CLEAN_COLOR) cleans++;
                if (e == gen7::CACHE_INVALIDATE7) invalidates++;
            }
            i += h.count + 1;
        }
        CHECK_EQ(cleans, every ? size_t(1) : size_t(0));
        CHECK_EQ(invalidates, every ? size_t(1) : size_t(0));
    }
}

// A multisample attachment of a format the event blit cannot average (turnip's blit_can_resolve: no float format, no
// channel past 10 bits) is resolved in sysmem; BGRA8's resolve stays in the tiles
TEST(a730_gmem_resolves_only_what_the_event_blit_can_average) {
    Rig r;
    for (const PixelFormat f : {PixelFormat::kBGRA8Unorm, PixelFormat::kRGBA16Float}) {
        TextureDesc cd;
        cd.type = TextureType::k2DMultisample;
        cd.samples = 4;
        cd.format = f;
        cd.width = 256;
        cd.height = 256;
        cd.usage = kTextureUsageRenderTarget;
        std::string why;
        auto ms = Texture::make(r.gpu, cd, &why);
        TextureDesc od;
        od.format = f;
        od.width = 256;
        od.height = 256;
        od.usage = kTextureUsageRenderTarget | kTextureUsageRead;
        auto out = Texture::make(r.gpu, od, &why);
        CHECK(ms != nullptr && out != nullptr);
        if (!ms || !out) return;
        RenderPass a;
        a.color0 = ms.get();
        a.store = StoreAction::kDontCare;
        a.resolve = out.get();
        render::GmemPlan p;
        why.clear();
        const bool tiled = render::gmemPlan(a, &p, &why, ~0u, kChipA730.id);
        CHECK_EQ(tiled, f == PixelFormat::kBGRA8Unorm);
        if (!tiled) CHECK(why.find("blit_can_resolve") != std::string::npos);
    }
}

// ...and so in a binned pass, where a tile's loads, draws and stores go behind its CP_COND_REG_EXEC (gmemCondLoadStore,
// gmemCondDraws): the words inside encoded for the A730 as well -- each event with a value written has WRITE_ENABLED,
// none has an A6xx timestamp code. Built for an A6xx, the CCU flush wrote nothing and the tile's wait on it never
// ended: the GPU hung within minutes of every boot (December merge, adreno's dump at the hang).
TEST(a730_conditional_tiles_encode_their_events_for_the_a730) {
    Rig r;
    auto t = a730Target(r, 828, 1792);
    if (!t) return;
    RenderPass a;
    a.color0 = t.get();
    render::GmemPlan p;
    CHECK(render::gmemPlan(a, &p, nullptr, ~0u, kChipA730.id));
    pm4::Stream s(kChipA730.id);
    render::Options o;
    o.gmemBinning = true;
    render::encodeGmem(s, a, p, {{0x100000, 4}}, 0x200000, o, 1, 1, true, 0, nullptr, 0x400000);
    size_t conds = 0, flushes = 0, bad = 0, tests = 0, ocTests = 0, ocLoads = 0, ocLoadsFirst = 0;
    const auto& w = s.words();
    for (size_t i = 0; i < w.size();) {
        const auto h = pm4::decode(w[i]);
        if (h.kind == pm4::Header::kCommand && h.opcode == a6xx::CP_COND_REG_EXEC) conds++;
        // (each tile's visibility from the on-chip memory the binning pass's VSC_STATE copy was loaded into, first)
        if (h.kind == pm4::Header::kCommand && h.opcode == gen7::CP_MEM_TO_OC_MEM && h.count == 4 && w[i + 1] == a6xx::kNumVscPipes) {
            ocLoads++;
            if (tests == 0) ocLoadsFirst++;
        }
        if (h.kind == pm4::Header::kCommand && h.opcode == a6xx::CP_REG_TEST) {
            tests++;
            if ((w[i + 1] & gen7::kRegTestSourceOcMem) != 0 && (w[i + 1] & 0x3ffffu) < a6xx::kNumVscPipes) ocTests++;
        }
        if (h.kind == pm4::Header::kCommand && h.opcode == gen7::CP_EVENT_WRITE7) {
            const uint32_t w0 = w[i + 1], e = w0 & 0xff;
            const bool write = (w0 & gen7::CP_EVENT_WRITE7_0_WRITE_ENABLED) != 0;
            if ((h.count == 4) != write || e == a6xx::PC_CCU_FLUSH_COLOR_TS || e == a6xx::PC_CCU_FLUSH_DEPTH_TS ||
                e == a6xx::CACHE_FLUSH_TS) {
                bad++;
            }
            if (e == gen7::CCU_CLEAN_COLOR && write) flushes++;
        }
        i += h.count + 1;
    }
    CHECK(conds >= size_t(p.tiles()));
    CHECK(flushes >= size_t(p.tiles()));
    CHECK_EQ(bad, size_t(0));
    CHECK_EQ(tests, size_t(p.tiles()));
    CHECK_EQ(ocTests, tests);
    CHECK_EQ(ocLoads, size_t(1));
    CHECK_EQ(ocLoadsFirst, size_t(1));
}

// A binned 4x pass that loads its samples and resolves them: the resolve runs in every tile whatever the tile's
// visibility bit, so the load must too (turnip's cond_load_allowed: !will_be_resolved). With the load conditional an
// empty tile resolved what GMEM held from the tile before -- CoreAnimation's passes on the phone, every empty tile of
// the home screen garbage. The samples' own store (Store: StoreAndMultisampleResolve) stays conditional.
TEST(a730_a_resolved_attachment_is_loaded_in_every_tile) {
    Rig r;
    TextureDesc cd;
    cd.type = TextureType::k2DMultisample;
    cd.samples = 4;
    cd.format = PixelFormat::kBGRA8Unorm;
    cd.width = 828;
    cd.height = 1792;
    cd.usage = kTextureUsageRenderTarget;
    std::string why;
    auto t = Texture::make(r.gpu, cd, &why);
    auto out = a730Target(r, 828, 1792);
    CHECK(t != nullptr && out != nullptr);
    if (t == nullptr || out == nullptr) return;
    for (int keep = 0; keep < 2; keep++) {
        RenderPass a;
        a.color0 = t.get();
        a.load = LoadAction::kLoad;
        a.store = keep ? StoreAction::kStore : StoreAction::kDontCare;
        a.resolve = out.get();
        render::GmemPlan p;
        CHECK(render::gmemPlan(a, &p, nullptr, ~0u, kChipA730.id));
        pm4::Stream s(kChipA730.id);
        render::Options o;
        o.gmemBinning = true;
        o.gmemCondDraws = false;
        render::encodeGmem(s, a, p, {{0x100000, 4}}, 0x200000, o, 1, keep ? 1u : 0u, false, 0, nullptr, 0x400000, true, true, false, 1);
        size_t conds = 0;
        const auto& w = s.words();
        for (size_t i = 0; i < w.size();) {
            const auto h = pm4::decode(w[i]);
            if (h.kind == pm4::Header::kCommand && h.opcode == a6xx::CP_COND_REG_EXEC) conds++;
            i += h.count + 1;
        }
        CHECK(p.tiles() > 1);
        CHECK_EQ(conds, keep ? size_t(p.tiles()) : size_t(0));
    }
}

// One CP_WAIT_FOR_IDLE a pass after its stores, the last tile's, as gallium's tiles on the A730 have none between them;
// after every tile's with gmemTileWfi, with concurrent resolves (the stores then overlap what follows) and on the A6XX
TEST(a730_tiles_wait_once_a_pass_after_their_stores) {
    Rig r;
    auto t = a730Target(r, 1440, 3216);
    if (!t) return;
    RenderPass a;
    a.color0 = t.get();
    struct { bool a730, every, resolve, fetch, waitsEach; } const cases[] = {
        {true, false, false, false, false}, {true, false, false, true, false}, {true, true, false, false, true},
        {true, false, true, false, true},   {false, false, false, false, true}};
    for (const auto& c : cases) {
        const uint32_t chip = c.a730 ? kChipA730.id : kChipA635.id;
        render::GmemPlan p;
        CHECK(render::gmemPlan(a, &p, nullptr, ~0u, chip));
        CHECK(p.tiles() > 1);
        pm4::Stream s(chip);
        render::Options o;
        o.gmemTileWfi = c.every;
        o.gen7ConcurrentResolve = c.resolve;
        render::encodeGmem(s, a, p, {{0x100000, 4}}, 0x200000, o, 1, 1, c.fetch);
        // between a tile's RM6_BIN_RESOLVE and its RM6_BIN_RENDER_END: whether it waited
        std::vector<bool> waited;
        bool resolving = false;
        const auto& w = s.words();
        for (size_t i = 0; i < w.size();) {
            const auto h = pm4::decode(w[i]);
            if (h.kind == pm4::Header::kCommand && h.opcode == a6xx::CP_SET_MARKER) {
                resolving = (w[i + 1] & 0xf) == a6xx::RM6_BIN_RESOLVE;
                if (resolving) waited.push_back(false);
            } else if (h.kind == pm4::Header::kCommand && h.opcode == pm4::kWaitForIdle && resolving) {
                waited.back() = true;
            }
            i += h.count + 1;
        }
        CHECK_EQ(waited.size(), size_t(p.tiles()));
        for (size_t k = 0; k < waited.size(); k++) CHECK_EQ(bool(waited[k]), c.waitsEach || k + 1 == waited.size());
    }
}

// the stream's A7XX tile words as freedreno's FD730 writes them, and the sysmem state back after the tiles
TEST(a730_gmem_pass_writes_the_a7xx_tile_registers) {
    Rig r;
    auto t = a730Target(r, 1440, 3216);
    if (!t) return;
    RenderPass a;
    a.color0 = t.get();
    render::GmemPlan p;
    CHECK(render::gmemPlan(a, &p, nullptr, ~0u, kChipA730.id));
    pm4::Stream s(kChipA730.id);
    render::Options o;
    render::encodeGmem(s, a, p, {{0x100000, 4}}, 0x200000, o, 1, 1, false);
    std::map<uint32_t, std::vector<uint32_t>> writes;
    const auto& w = s.words();
    for (size_t i = 0; i < w.size();) {
        const auto h = pm4::decode(w[i]);
        if (h.kind == pm4::Header::kRegisters) {
            for (uint32_t k = 0; k < h.count; k++) writes[h.reg + k].push_back(w[i + 1 + k]);
        }
        i += h.count + 1;
    }
    auto first = [&](uint32_t reg) { return writes[reg].empty() ? ~0u : writes[reg].front(); };
    auto last = [&](uint32_t reg) { return writes[reg].empty() ? ~0u : writes[reg].back(); };
    CHECK_EQ(first(gen7::REG_A7XX_RB_CCU_CNTL2), 0xfc600000u);   // the colour cache an eighth at 0x1f8000
    CHECK_EQ(last(gen7::REG_A7XX_RB_CCU_CNTL2), 0x80000000u);    // and back where sysmem has it
    CHECK_EQ(first(0x8812), 0u);
    CHECK_EQ(last(0x8812), 0x3ffu);
    CHECK_EQ(first(0x8e06), 0u);
    CHECK_EQ(last(0x8e06), 0x02080000u);
    CHECK_EQ(first(gen7::REG_A7XX_RB_BLIT_CLEAR_MODE), 1u);
    CHECK_EQ(last(gen7::REG_A7XX_RB_BLIT_CLEAR_MODE), 0u);
    // GRAS/RB_BIN_CONTROL: RENDERING_PASS, LRZ feedback EARLY_LRZ_LATE_Z, no BUFFERS_LOCATION
    const uint32_t bin = (p.binW >> 5) | (p.binH >> 4) << 8 | 2u << 24;
    CHECK_EQ(first(0x80a1), bin);
    CHECK_EQ(first(0x8800), bin);
    CHECK(writes[0x8e07].empty());   // (the A6XX's split register is not the A7XX's)
    CHECK_EQ(first(0x8801), 0u);     // RB_RENDER_CNTL: TYPE_TILED
}

TEST(a730_clear_in_gmem_comes_out_as_the_fill_does) {
    std::vector<uint8_t> got[2];
    for (int gm = 0; gm < 2; gm++) {
        Rig r;
        auto t = a730Target(r, 100, 37);
        if (!t) return;
        a730FillCoords(*t);
        RenderPass a;
        a.color0 = t.get();
        a.load = LoadAction::kClear;
        const double c[4] = {0.25, 0.5, 0.75, 0.6};
        for (int k = 0; k < 4; k++) a.clearColor[k] = c[k];
        render::Options o;
        o.gmem = gm != 0;
        Draw d = a730Whole(100, 37);
        d.viewport = Viewport{40, 10, 30, 12, 0, 1};
        const Program flat{kernels::a730_tri_flat_vs_air, kernels::a730_tri_flat_fs_air, Linkage{}, "flat"};
        auto cb = r.queue->commandBuffer();
        CHECK(cb->draw(flat, a, d, {}, {}, o));
        finish(cb);
        CHECK_EQ(r.fake->stats().faults, 0u);
        if (r.fake->stats().faults) std::printf("       %s\n", r.fake->stats().lastFault.c_str());
        CHECK_EQ(r.fake->stats().tileClears, gm ? 1u : 0u);
        const uint8_t* px = static_cast<const uint8_t*>(t->contents());
        for (uint32_t y = 0; y < 37; y++) got[gm].insert(got[gm].end(), px + y * t->bytesPerRow(), px + y * t->bytesPerRow() + 400);
    }
    CHECK(got[0] == got[1]);
}

TEST(a730_binned_gmem_pass_bins_its_draws_then_tells_each_tile_its_streams) {
    Rig r;
    auto t = a730Target(r, 1440, 3216);
    if (!t) return;
    a730FillCoords(*t);
    RenderPass a;
    a.color0 = t.get();
    render::GmemPlan p;
    CHECK(render::gmemPlan(a, &p, nullptr, ~0u, kChipA730.id));
    render::Options o;
    o.gmemBinning = true;
    const Program flat{kernels::a730_tri_flat_vs_air, kernels::a730_tri_flat_fs_air, Linkage{}, "flat"};
    auto cb = r.queue->commandBuffer();
    for (int i = 0; i < 3; i++) CHECK(cb->draw(flat, a, a730Whole(1440, 3216), {}, {}, o));
    finish(cb);
    const auto s = r.fake->stats();
    CHECK_EQ(s.faults, 0u);
    if (s.faults) std::printf("       %s\n", s.lastFault.c_str());
    CHECK(s.binningPasses == 1 && s.binnedDraws == 3 && s.binData == p.tiles() && s.tiles == p.tiles());
    CHECK_EQ(s.lastDraw.visCull, 1u);
    CHECK_EQ(a730CoordsWrong(*t), 0u);
    CHECK_EQ(cb->counts().binnedPasses, 1u);
}

// The draw-state memo (render.cpp: steps 4-8 for the last pass, 12-14 and the link by pipeline) writes the words the
// steps would have written: two pipelines in turn, into two targets, with and without textures and blending, the same
// stream with the memo on (each case twice, so that the second is served from it) as with it off.
TEST(a730_state_memo_writes_the_same_words) {
    Rig r;
    std::string why;
    TextureDesc td;
    td.width = 64;
    td.height = 64;
    td.format = PixelFormat::kRGBA8Unorm;
    td.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    auto a = Texture::make(r.gpu, td, &why), b = Texture::make(r.gpu, td, &why);
    td.width = td.height = 4;
    td.usage = kTextureUsageRead;
    auto tex = Texture::make(r.gpu, td, &why);
    CHECK(a != nullptr && b != nullptr && tex != nullptr);
    if (!a || !b || !tex) return;
    Sampler smp;
    CHECK(makeSampler(SamplerDesc{}, &smp, &why));
    const Program flat{kernels::a730_tri_flat_vs_air, kernels::a730_tri_flat_fs_air, Linkage{}, "flat"};
    Program textured{kernels::a730_tri_color_vs_air, kernels::a730_tri_tex_fs_air, Linkage{}, "tex"};
    textured.blend = ColorBlend{true, 0, 0, 1, 5, 1, 5, 0xf};
    auto table = r.buffer(render::kTableBytes);
    Bindings fsb;
    fsb.textures = {tex.get()};
    fsb.samplers = {&smp};
    auto record = [&](bool memo) {
        render::setStateMemo(memo);
        pm4::Stream s(kChipA730.id);
        for (int round = 0; round < 2; round++) {
            for (const Texture* target : {a.get(), b.get()}) {
                RenderPass pass;
                pass.color0 = target;
                for (int k = 0; k < 2; k++) {
                    Draw d;
                    d.vertexCount = 6;
                    d.viewport = Viewport{0, 0, 64, 64, 0, 1};
                    d.scissor = Scissor{uint32_t(8 * k), 0, 16, 16};
                    const Program& p = k == 0 ? flat : textured;
                    CHECK(render::encodeInPass(s, p, pass, d, Bindings{}, k == 0 ? Bindings{} : fsb, 0x100000, 0x200000, table->gpuAddress(),
                                               static_cast<uint8_t*>(table->contents()), &why, render::Options{}));
                }
            }
        }
        return s.words();
    };
    const std::vector<uint32_t> off = record(false), on = record(true);
    render::setStateMemo(true);
    CHECK(!off.empty());
    CHECK_EQ(off.size(), on.size());
    CHECK(off == on);
}

namespace {
uint32_t countOpcode(const std::vector<uint32_t>& w, uint32_t opcode) {
    uint32_t n = 0;
    for (size_t i = 0; i < w.size();) {
        const pm4::Header h = pm4::decode(w[i]);
        if (h.kind == pm4::Header::kCommand && h.opcode == opcode) n++;
        i += 1 + h.count;
    }
    return n;
}
uint32_t countGen7Event(const std::vector<uint32_t>& w, uint32_t ev) {
    uint32_t n = 0;
    for (size_t i = 0; i < w.size();) {
        const pm4::Header h = pm4::decode(w[i]);
        if (h.kind == pm4::Header::kCommand && h.opcode == gen7::CP_EVENT_WRITE7 && h.count >= 1 && (w[i + 1] & 0xffu) == ev) n++;
        i += 1 + h.count;
    }
    return n;
}
uint32_t countDisableAllDrawStates(const std::vector<uint32_t>& w) {
    uint32_t n = 0;
    for (size_t i = 0; i < w.size();) {
        const pm4::Header h = pm4::decode(w[i]);
        if (h.kind == pm4::Header::kCommand && h.opcode == a6xx::CP_SET_DRAW_STATE && h.count >= 1 &&
            (w[i + 1] & a6xx::CP_SET_DRAW_STATE__0_DISABLE_ALL_GROUPS) != 0)
            n++;
        i += 1 + h.count;
    }
    return n;
}
}  // namespace

TEST(a730_cheap_dispatch_chain) {
    RecordingTransport* rec = nullptr;
    FakeGpu* fake = nullptr;
    Gpu gpu([&] {
        auto f = std::make_unique<FakeGpu>(false, 0, true, kChipA730.id);
        fake = f.get();
        auto t = std::make_unique<RecordingTransport>(std::move(f));
        rec = t.get();
        return t;
    }());
    std::string why;
    auto queue = CommandQueue::make(gpu, &why);
    CHECK(queue != nullptr);
    auto b1 = newBuffer(gpu, 4096, &why);
    auto b2 = newBuffer(gpu, 4096, &why);
    auto b3 = newBuffer(gpu, 4096, &why);
    auto cbuf = newBuffer(gpu, 4096, &why);
    CHECK(b1 && b2 && b3 && cbuf);
    static_cast<uint32_t*>(cbuf->contents())[0] = 0x1111u;

    const uint32_t groups[3] = {1, 1, 1}, local[3] = {64, 1, 1};
    // D1: fill_id writes b1 (SSBO 0), reads cbuf (UBO 1)
    // D2: fill_id writes b2 (SSBO 0), reads b1 (UBO 1) -> UCHE->UCHE RAW on b1 (CCHE_INVALIDATE + WFI)
    // D3: fill_id writes b3 (SSBO 0), reads cbuf (UBO 1) -> disjoint from D2 outputs (no WFI between D2 and D3!)
    auto cb = queue->commandBuffer();
    CHECK(cb->dispatch(kernels::a730_fill_id_air, groups, local, std::vector<Binding>{{b1.get(), 0}, {cbuf.get(), 0}}));
    const size_t afterD1 = cb->streamWords();
    CHECK(cb->dispatch(kernels::a730_fill_id_air, groups, local, std::vector<Binding>{{b2.get(), 0}, {b1.get(), 0}}));
    const size_t afterD2 = cb->streamWords();
    CHECK(cb->dispatch(kernels::a730_fill_id_air, groups, local, std::vector<Binding>{{b3.get(), 0}, {cbuf.get(), 0}}));
    finish(cb);
    CHECK_EQ(fake->stats().faults, 0u);
    CHECK_EQ(fake->stats().dispatches, 3u);

    const std::vector<uint32_t>& w = rec->last;
    CHECK_EQ(countOpcode(w, gen7::CP_THREAD_CONTROL), 2u);   // the command buffer's first packet, and the one preamble's
    CHECK_EQ(countGen7Event(w, a6xx::RB_DONE_TS), 0u);
    CHECK_EQ(countOpcode(w, a6xx::CP_WAIT_REG_MEM), 0u);
    CHECK_EQ(countOpcode(w, a6xx::CP_WAIT_MEM_GTE), 0u);
    CHECK_EQ(countGen7Event(w, gen7::CACHE_CLEAN), 1u);
    CHECK_EQ(countOpcode(w, gen7::CP_CCHE_INVALIDATE), 1u);

    // D1 -> D2 has CCHE_INVALIDATE + WFI; D2 -> D3 has no WFI before CP_EXEC_CS
    std::vector<uint32_t> slice12(w.begin() + afterD1, w.begin() + afterD2);
    std::vector<uint32_t> slice23(w.begin() + afterD2, w.end());
    CHECK_EQ(countOpcode(slice12, gen7::CP_CCHE_INVALIDATE), 1u);
    CHECK_EQ(countOpcode(slice12, pm4::kWaitForIdle), 1u);
    CHECK_EQ(countOpcode(slice23, gen7::CP_CCHE_INVALIDATE), 0u);
    // slice23 ends with submit's trailing WFI (1), not a pre-D3 WFI (would be 2)
    CHECK_EQ(countOpcode(slice23, pm4::kWaitForIdle), 1u);
}

TEST(a730_cheap_pass_breaks_cc_pattern) {
    struct Restore {
        bool cheap;
        uint32_t weight;
        bool floorOn;
        ~Restore() {
            gCheapBreaks.store(cheap, std::memory_order_relaxed);
            gReopenFetchWeight.store(weight, std::memory_order_relaxed);
            gReopenGmemFloor.store(floorOn, std::memory_order_relaxed);
        }
    } restore{cheapBreaks(), reopenFetchWeight(), reopenGmemFloor()};

    const Program flat{kernels::a730_tri_flat_vs_air, kernels::a730_tri_flat_fs_air, Linkage{}, "flat"};
    const Program fbProg{kernels::a730_tri_flat_vs_air, kernels::a730_tri_fb_fs_air, Linkage{}, "fb"};
    const Program texProg{kernels::a730_tri_color_vs_air, kernels::a730_tri_tex_fs_air, Linkage{}, "tex"};

    auto runCC = [&](bool cheap, std::vector<uint32_t>* outWords, size_t* outBeforeP4) {
        gCheapBreaks.store(cheap, std::memory_order_relaxed);
        RecordingTransport* rec = nullptr;
        FakeGpu* fake = nullptr;
        Gpu gpu([&] {
            auto f = std::make_unique<FakeGpu>(false, 0, true, kChipA730.id);
            fake = f.get();
            auto t = std::make_unique<RecordingTransport>(std::move(f));
            rec = t.get();
            return t;
        }());
        std::string why;
        auto queue = CommandQueue::make(gpu, &why);
        CHECK(queue != nullptr);
        auto fTex = a730Target(gpu, 64, 64);
        auto iTex = a730Target(gpu, 64, 64);
        TextureDesc wDesc;
        wDesc.width = 64;
        wDesc.height = 64;
        wDesc.format = PixelFormat::kBGRA8Unorm;
        wDesc.usage = kTextureUsageRenderTarget | kTextureUsageRead | kTextureUsageWrite;
        auto u2 = Texture::make(gpu, wDesc, &why);
        auto b1 = newBuffer(gpu, 4096, &why);
        auto b2 = newBuffer(gpu, 4096, &why);
        auto freshTex = a730Target(gpu, 64, 64);
        CHECK(fTex && iTex && u2 && b1 && b2 && freshTex);
        Sampler smp;
        CHECK(makeSampler(SamplerDesc{}, &smp, &why));

        auto cb = queue->commandBuffer();
        cb->setNamePasses(true);
        cb->setGmem(true);
        cb->setGmemMinDraws(56);
        RenderPass p1;
        p1.color0 = fTex.get();
        p1.load = LoadAction::kClear;
        CHECK(cb->draw(flat, p1, a730Whole(64, 64), {}, {}));

        // D1: tex_col16 reads fTex and writes b1; D2: fill_id reads b1 and writes b2; D3: tex_fill_h writes u2
        const uint32_t groups[3] = {1, 1, 1}, local64[3] = {64, 1, 1}, local8[3] = {8, 8, 1};
        Bindings db1;
        db1.buffers = {{b1.get(), 0}};
        db1.textures = {fTex.get()};
        CHECK(cb->dispatch(kernels::a730_tex_col16_air, groups, local8, db1));

        CHECK(cb->dispatch(kernels::a730_fill_id_air, groups, local64, std::vector<Binding>{{b2.get(), 0}, {b1.get(), 0}}));

        Bindings db3;
        db3.textures = {u2.get()};
        CHECK(cb->dispatch(kernels::a730_tex_fill_h_air, groups, local8, db3));

        // Pass 2: draw reading u2 into iTex (fresh target, kClear)
        RenderPass p2;
        p2.color0 = iTex.get();
        p2.load = LoadAction::kClear;
        Bindings fsb2;
        fsb2.textures = {u2.get()};
        fsb2.samplers = {&smp};
        CHECK(cb->draw(texProg, p2, a730Whole(64, 64), {}, fsb2));

        // Pass 3: reopen fTex (kLoad, reading iTex, with fbRead)
        RenderPass p3;
        p3.color0 = fTex.get();
        p3.load = LoadAction::kLoad;
        Bindings fsb3;
        fsb3.textures = {iTex.get()};
        fsb3.samplers = {&smp};
        CHECK(cb->draw(texProg, p3, a730Whole(64, 64), {}, fsb3));
        CHECK(cb->draw(fbProg, p3, a730Whole(64, 64), {}, {}));
        if (outBeforeP4) *outBeforeP4 = cb->streamWords();

        // Pass 4: fresh target with kClear + fbRead should still qualify for GMEM!
        RenderPass p4;
        p4.color0 = freshTex.get();
        p4.load = LoadAction::kClear;
        CHECK(cb->draw(fbProg, p4, a730Whole(64, 64), {}, {}));

        finish(cb);
        if (fake->stats().faults) std::printf("       fault(cheap=%d): %s\n", int(cheap), fake->stats().lastFault.c_str());
        CHECK_EQ(fake->stats().faults, 0u);
        *outWords = rec->last;
        const auto& sync = cb->syncCounts();
        CHECK_EQ(sync.color, countGen7Event(*outWords, gen7::CCU_CLEAN_COLOR));
        CHECK_EQ(sync.idle, countOpcode(*outWords, pm4::kWaitForIdle));
        if (cheap) {
            CHECK_EQ(sync.readColor, 2u);  // fTex to D1, iTex to pass 3
            CHECK(sync.readIdle >= sync.readColor);
        }
        return cb->counts();
    };

    std::vector<uint32_t> cheapWords, legacyWords;
    size_t beforeP4 = 0;
    const auto countsCheap = runCC(true, &cheapWords, &beforeP4);
    CHECK(beforeP4 <= cheapWords.size());
    std::vector<uint32_t> preP4Words(cheapWords.begin(), cheapWords.begin() + std::min(beforeP4, cheapWords.size()));
    CHECK_EQ(countOpcode(cheapWords, gen7::CP_THREAD_CONTROL), 2u);   // the command buffer's first packet, and the one preamble's
    CHECK_EQ(countDisableAllDrawStates(preP4Words), 1u);
    CHECK_EQ(countOpcode(preP4Words, a6xx::CP_WAIT_REG_MEM), 2u);     // only p1/p2 kClear clears; 0 from pass tails/dispatches/fbRead
    CHECK_EQ(countOpcode(cheapWords, a6xx::CP_WAIT_MEM_GTE), 0u);
    CHECK_EQ(countGen7Event(cheapWords, a6xx::RB_DONE_TS), 0u);
    // Reopened Pass 3 chose sysmem while fresh Pass 4 with fbRead chose GMEM -> 1 GMEM pass (Pass 4)
    CHECK_EQ(countsCheap.gmemPasses, 1u);

    const auto countsLegacy = runCC(false, &legacyWords, nullptr);
    for (const auto* words : {&cheapWords, &legacyWords}) {
        std::printf("       CC pattern (%s) color=%u depth=%u cache=%u idle=%u reg_mem=%u mem_gte=%u\n",
                    words == &cheapWords ? "cheap" : "legacy",
                    countGen7Event(*words, gen7::CCU_CLEAN_COLOR), countGen7Event(*words, gen7::CCU_CLEAN_DEPTH),
                    countGen7Event(*words, gen7::CACHE_CLEAN), countOpcode(*words, pm4::kWaitForIdle),
                    countOpcode(*words, a6xx::CP_WAIT_REG_MEM), countOpcode(*words, a6xx::CP_WAIT_MEM_GTE));
    }
    CHECK(countOpcode(legacyWords, gen7::CP_THREAD_CONTROL) > 1u);
    CHECK(countOpcode(legacyWords, a6xx::CP_WAIT_REG_MEM) > 0u);
    CHECK(countOpcode(legacyWords, a6xx::CP_WAIT_MEM_GTE) > 0u);
    // Legacy floor forces reopened Pass 3 to GMEM as well -> 2 GMEM passes (Pass 3 + Pass 4)
    CHECK_EQ(countsLegacy.gmemPasses, 2u);
}

TEST(a730_cheap_breaks_hazards_war_and_append) {
    RecordingTransport* rec = nullptr;
    FakeGpu* fake = nullptr;
    Gpu gpu([&] {
        auto f = std::make_unique<FakeGpu>(false, 0, true, kChipA730.id);
        fake = f.get();
        auto t = std::make_unique<RecordingTransport>(std::move(f));
        rec = t.get();
        return t;
    }());
    std::string why;
    auto queue = CommandQueue::make(gpu, &why);
    CHECK(queue != nullptr);
    auto x = newBuffer(gpu, 4096, &why);
    auto y = newBuffer(gpu, 4096, &why);
    auto cbuf = newBuffer(gpu, 4096, &why);
    auto tex = a730Target(gpu, 64, 64);
    auto texOut = a730Target(gpu, 64, 64);
    TextureDesc wDesc;
    wDesc.width = 64;
    wDesc.height = 64;
    wDesc.format = PixelFormat::kBGRA8Unorm;
    wDesc.usage = kTextureUsageRenderTarget | kTextureUsageRead | kTextureUsageWrite;
    auto rwTex = Texture::make(gpu, wDesc, &why);
    CHECK(x && y && cbuf && tex && texOut && rwTex);

    const uint32_t groups[3] = {1, 1, 1}, local[3] = {64, 1, 1};
    // 1. WAR hazard: D1 reads x (UBO 1), writes y; D2 writes x (SSBO 0) -> WFI between D1 and D2
    {
        auto cb = queue->commandBuffer();
        CHECK(cb->dispatch(kernels::a730_fill_id_air, groups, local, std::vector<Binding>{{y.get(), 0}, {x.get(), 0}}));
        const size_t afterD1 = cb->streamWords();
        CHECK(cb->dispatch(kernels::a730_fill_id_air, groups, local, std::vector<Binding>{{x.get(), 0}, {cbuf.get(), 0}}));
        finish(cb);
        if (fake->stats().faults) std::printf("       fault(war): %s\n", fake->stats().lastFault.c_str());
        CHECK_EQ(fake->stats().faults, 0u);
        std::vector<uint32_t> between(rec->last.begin() + afterD1, rec->last.end());
        CHECK(countOpcode(between, pm4::kWaitForIdle) >= 2u);   // pre-D2 WAR WFI + submit WFI
    }

    const Program flat{kernels::a730_tri_flat_vs_air, kernels::a730_tri_flat_fs_air, Linkage{}, "flat"};
    // Independent sysmem targets can share one final clean, even past upstream's 16-target limit.
    {
        auto cb = queue->commandBuffer();
        cb->setGmem(false);
        std::shared_ptr<Texture> targets[17];
        RenderPass p;
        p.load = LoadAction::kDontCare;
        for (auto& target : targets) {
            target = a730Target(gpu, 64, 64);
            CHECK(target != nullptr);
            p.color0 = target.get();
            CHECK(cb->draw(flat, p, a730Whole(64, 64), {}, {}));
        }
        finish(cb);
        CHECK_EQ(fake->stats().faults, 0u);
        CHECK_EQ(countGen7Event(rec->last, gen7::CCU_CLEAN_COLOR), 1u);
    }
    // 2. append() with dirty CCU state in parent CB and child CB
    {
        auto cb = queue->commandBuffer();
        cb->setGmem(false);
        RenderPass p;
        p.color0 = tex.get();
        CHECK(cb->draw(flat, p, a730Whole(64, 64), {}, {}));
        auto child = queue->commandBuffer();
        child->setGmem(false);
        RenderPass pChild;
        pChild.color0 = texOut.get();
        CHECK(child->draw(flat, pChild, a730Whole(64, 64), {}, {}));
        CHECK(cb->append(*child));
        finish(cb);
        if (fake->stats().faults) std::printf("       fault(append): %s\n", fake->stats().lastFault.c_str());
        CHECK_EQ(fake->stats().faults, 0u);
        CHECK_EQ(countGen7Event(rec->last, gen7::CCU_CLEAN_COLOR), 2u);   // flushed parent before child + child at end
    }

    // 3. UCHE -> CCU hazard: compute image write to rwTex, then sysmem render pass into rwTex
    {
        auto cb = queue->commandBuffer();
        cb->setGmem(false);
        const uint32_t loc2[3] = {8, 8, 1};
        Bindings db;
        db.textures = {rwTex.get()};
        CHECK(cb->dispatch(kernels::a730_tex_fill_h_air, groups, loc2, db));
        const size_t afterDisp = cb->streamWords();
        RenderPass p;
        p.color0 = rwTex.get();
        p.load = LoadAction::kLoad;
        CHECK(cb->draw(flat, p, a730Whole(64, 64), {}, {}));
        const size_t afterDraw = cb->streamWords();
        finish(cb);
        if (fake->stats().faults) std::printf("       fault(uche->ccu): %s\n", fake->stats().lastFault.c_str());
        CHECK_EQ(fake->stats().faults, 0u);
        CHECK(afterDraw <= rec->last.size());
        std::vector<uint32_t> between(rec->last.begin() + afterDisp, rec->last.begin() + std::min(afterDraw, rec->last.size()));
        CHECK_EQ(countGen7Event(between, gen7::CACHE_CLEAN), 1u);
        CHECK(countGen7Event(between, a6xx::PC_CCU_INVALIDATE_COLOR) >= 1u);
    }

    // 4. GMEM -> UCHE hazard: GMEM writes tex, compute reads tex as sampled texture (CACHE_INVALIDATE7)
    {
        auto cb = queue->commandBuffer();
        cb->setGmem(true);
        RenderPass p;
        p.color0 = tex.get();
        CHECK(cb->draw(flat, p, a730Whole(64, 64), {}, {}));
        const size_t afterPass = cb->streamWords();
        const uint32_t loc2[3] = {8, 8, 1};
        Bindings db;
        db.buffers = {{x.get(), 0}};
        db.textures = {tex.get()};
        CHECK(cb->dispatch(kernels::a730_tex_col16_air, groups, loc2, db));
        finish(cb);
        if (fake->stats().faults) std::printf("       fault(gmem->uche): %s\n", fake->stats().lastFault.c_str());
        CHECK_EQ(fake->stats().faults, 0u);
        std::vector<uint32_t> after(rec->last.begin() + afterPass, rec->last.end());
        CHECK(countGen7Event(after, gen7::CACHE_INVALIDATE7) >= 1u);
    }
}

TEST(a730_no_stamps_when_min_draws_set) {
    RecordingTransport* rec = nullptr;
    FakeGpu* fake = nullptr;
    Gpu gpu([&] {
        auto f = std::make_unique<FakeGpu>(false, 0, true, kChipA730.id);
        fake = f.get();
        auto t = std::make_unique<RecordingTransport>(std::move(f));
        rec = t.get();
        return t;
    }());
    std::string why;
    auto queue = CommandQueue::make(gpu, &why);
    CHECK(queue != nullptr);
    auto tex = a730Target(gpu, 64, 64);
    CHECK(tex != nullptr);
    const Program flat{kernels::a730_tri_flat_vs_air, kernels::a730_tri_flat_fs_air, Linkage{}, "flat"};
    RenderPass p;
    p.color0 = tex.get();
    auto cb = queue->commandBuffer();
    cb->setGmemTuned(true);
    cb->setGmemMinDraws(56);
    CHECK(cb->draw(flat, p, a730Whole(64, 64), {}, {}));
    finish(cb);
    CHECK_EQ(fake->stats().faults, 0u);
    CHECK_EQ(countOpcode(rec->last, a6xx::CP_REG_TO_MEM), 0u);
}

TEST(a730_split_groups_dual_gmem_and_fbread_with_disable_transitions) {
    const uint32_t was = render::drawState();
    struct Restore { uint32_t was; ~Restore() { render::setDrawState(was); } } restore{was};
    FakeGpu* fake = nullptr;
    Gpu gpu([&] { auto f = std::make_unique<FakeGpu>(false, 0, true, kChipA730.id); fake = f.get(); return f; }());
    fake->setRegroup(false);
    std::string why;
    auto queue = CommandQueue::make(gpu, &why);
    CHECK(queue != nullptr);
    auto rt = a730Target(gpu, 64, 64);
    auto tex = a730Target(gpu, 32, 32);
    CHECK(rt && tex);
    Sampler smp;
    CHECK(makeSampler(SamplerDesc{}, &smp, &why));
    const Program flat{kernels::a730_tri_flat_vs_air, kernels::a730_tri_flat_fs_air, Linkage{}, "flat"};
    const Program texProg{kernels::a730_tri_color_vs_air, kernels::a730_tri_tex_fs_air, Linkage{}, "tex"};
    const Program fbProg{kernels::a730_tri_flat_vs_air, kernels::a730_tri_fb_fs_air, Linkage{}, "fb"};

    RenderPass p;
    p.color0 = rt.get();
    p.load = LoadAction::kClear;
    RenderPass pLoad = p;
    pLoad.load = LoadAction::kLoad;
    Draw d = a730Whole(64, 64);
    Bindings fsb;
    fsb.textures = {tex.get()};
    fsb.samplers = {&smp};

    render::setDrawState(1);
    // 1) Dual GMEM/sysmem pass that stays in GMEM with tex -> flat -> flat -> fbRead -> flat
    {
        auto cb = queue->commandBuffer();
        cb->setGmem(true);
        cb->setGmemMinDraws(56);
        CHECK(cb->draw(texProg, p, d, {}, fsb));
        CHECK(cb->draw(flat, pLoad, d, {}, {}));
        const size_t at0 = cb->streamWords();
        CHECK(cb->draw(flat, pLoad, d, {}, {}));
        CHECK(cb->streamWords() - at0 <= 8u);
        CHECK(cb->draw(fbProg, pLoad, d, {}, {}));
        CHECK(cb->draw(flat, pLoad, d, {}, {}));
        finish(cb);
        if (fake->stats().faults) std::printf("       fake(gmem): %s\n", fake->stats().lastFault.c_str());
        CHECK_EQ(fake->stats().faults, 0u);
        CHECK_EQ(cb->counts().gmemPasses, 1u);
    }
    // 2) Dual GMEM/sysmem pass forced to fall back to sysmem mid-pass via visibility query
    {
        auto q2 = CommandQueue::make(gpu, &why);
        CHECK(q2 != nullptr);
        auto rt2 = a730Target(gpu, 96, 64);
        auto vis = newBuffer(gpu, 64, &why);
        CHECK(rt2 && vis);
        RenderPass p2;
        p2.color0 = rt2.get();
        p2.load = LoadAction::kClear;
        RenderPass p2Load = p2;
        p2Load.load = LoadAction::kLoad;
        Draw d2 = a730Whole(96, 64);
        Draw dv = d2;
        dv.visibility = vis.get();
        dv.visibilityMode = 1;
        dv.visibilityReset = true;
        auto cb = q2->commandBuffer();
        cb->setGmem(true);
        cb->setGmemMinDraws(56);
        CHECK(cb->draw(texProg, p2, d2, {}, fsb));
        CHECK(cb->draw(flat, p2Load, dv, {}, {}));   // falls back mid-pass to sysStream, moving sysDrawState
        CHECK(cb->draw(fbProg, p2Load, d2, {}, {}));
        CHECK(cb->draw(flat, p2Load, d2, {}, {}));
        finish(cb);
        if (fake->stats().faults) std::printf("       fake(fallback): %s\n", fake->stats().lastFault.c_str());
        CHECK_EQ(fake->stats().faults, 0u);
        CHECK_EQ(cb->counts().gmemPasses, 0u);
        CHECK_EQ(cb->counts().passes, 1u);
    }
}

// An attachment written for nothing on the A730 (GmemPlan::dead, render_test's an_attachment_written_for_nothing_has_no_bin):
// CoreAnimation's main pass at the phone's size, the screen and the path renderer's two, the stream's own state and in
// draw-state groups. Its like's third frame has the screen alone in the bins, every pixel still in place.
TEST(a730_an_attachment_written_for_nothing_has_no_bin) {
    for (uint32_t mode : {0u, 1u}) {
        const uint32_t was = render::drawState();
        render::setDrawState(mode);
        Rig r;
        const Program mrt{kernels::a730_tri_flat_vs_air, kernels::a730_tri_mrt_fs_air, Linkage{}, "mrt"};
        const uint32_t W = 1080, H = 2412;
        auto other = [&](PixelFormat f) {
            TextureDesc desc;
            desc.width = W;
            desc.height = H;
            desc.format = f;
            desc.usage = kTextureUsageRenderTarget | kTextureUsageRead;
            std::string why;
            auto t = Texture::make(r.gpu, desc, &why);
            CHECK(t != nullptr);
            return t;
        };
        auto t = a730Target(r, W, H);
        auto u = other(PixelFormat::kRGBA16Float), w = other(PixelFormat::kR32Float);
        a730FillCoords(*t);
        RenderPass a;
        a.color0 = t.get();
        a.more[0].texture = u.get();
        a.more[0].load = LoadAction::kDontCare;
        a.more[0].store = StoreAction::kDontCare;
        a.more[1].texture = w.get();
        a.more[1].load = LoadAction::kDontCare;
        a.more[1].store = StoreAction::kDontCare;
        auto frame = [&](uint32_t gmemOff) {
            const uint32_t before = r.fake->stats().tiles;
            auto cb = r.queue->commandBuffer();
            cb->setGmemMinDraws(1);
            cb->setGmemOff(gmemOff);
            for (int i = 0; i < 2; i++) CHECK(cb->draw(mrt, a, a730Whole(W, H), {}, {}));
            finish(cb);
            CHECK_EQ(r.fake->stats().faults, 0u);
            if (r.fake->stats().faults) std::printf("       %s\n", r.fake->stats().lastFault.c_str());
            CHECK(cb->counts().gmemPasses == 1 && cb->counts().passes == 1);
            return r.fake->stats().tiles - before;
        };
        const uint32_t all = frame(0), two = frame(CommandBuffer::kGmemKeepDead), one = frame(0);
        CHECK(two < all && one * 2 < two + 4);
        CHECK_EQ(a730CoordsWrong(*t), 0u);
        render::setDrawState(was);
    }
}

// An icon pass's shape on the A730 (iconservicesagent: 84 x 84, its colour loaded, its depth cleared in the tile, the
// draws depth-tested and writing it, one reading its target) through CommandBuffer::draw in GMEM, with draw-state groups
// off and on (the phone's: metal_drawstate=1). The grouped draws once named the depth's bin at GMEM 0, over colour 0's:
// the fake faults on bins that overlap, and on a depth clear before the depth's registers name its bin.
// HAKIOS_A730_SUBMIT_RD=PREFIX writes the submissions as PREFIX-depth0.rd and -depth1.rd for cffdump beside freedreno's
// (device-info/2026-11-28-a730-gmem, FD_GMEM_DEPTH)
TEST(a730_depth_pass_in_tiles_names_the_depths_own_bin) {
    const uint32_t was = render::drawState();
    struct Restore { uint32_t was; ~Restore() { render::setDrawState(was); } } restore{was};
    for (const uint32_t mode : {0u, 1u}) {
        render::setDrawState(mode);
        const char* env = std::getenv("HAKIOS_A730_SUBMIT_RD");
        RecordingTransport* rec = nullptr;
        Gpu gpu([&] {
            auto t = std::make_unique<RecordingTransport>(std::make_unique<FakeGpu>(false, 0, true, kChipA730.id));
            rec = t.get();
            return t;
        }());
        rec->fake()->setRegroup(false);
        std::string why;
        auto queue = CommandQueue::make(gpu, &why);
        CHECK(queue != nullptr);
        if (!queue) return;
        auto t = a730Target(gpu, 84, 84);
        TextureDesc dd;
        dd.width = dd.height = 84;
        dd.format = PixelFormat::kDepth32Float;
        dd.usage = kTextureUsageRenderTarget;
        auto ds = Texture::make(gpu, dd, &why);
        CHECK(t != nullptr && ds != nullptr);
        if (!t || !ds) return;
        RenderPass a;
        a.color0 = t.get();
        a.load = LoadAction::kLoad;
        a.depth = ds.get();
        a.depthLoad = LoadAction::kClear;
        a.clearDepth = 1.0;
        const Program flat{kernels::a730_tri_flat_vs_air, kernels::a730_tri_flat_fs_air, Linkage{}, "flat"};
        const Program fbProg{kernels::a730_tri_flat_vs_air, kernels::a730_tri_fb_fs_air, Linkage{}, "fb"};
        Draw d = a730Whole(84, 84);
        d.depth = DepthState{1, true};
        auto cb = queue->commandBuffer();
        cb->setGmem(true);
        CHECK(cb->draw(flat, a, d, {}, {}));
        CHECK(cb->draw(fbProg, a, d, {}, {}));
        CHECK(cb->draw(flat, a, d, {}, {}));
        if (env) rec->path = std::string(env) + "-depth" + std::to_string(mode) + ".rd";
        cb->commit();
        cb->waitUntilCompleted();
        CHECK_EQ(cb->status(), CommandBuffer::kCompleted);
        CHECK(cb->counts().gmemPasses >= 1u);
        CHECK_EQ(rec->fake()->stats().faults, 0u);
        if (rec->fake()->stats().faults) std::printf("       draw-state %u: %s\n", mode, rec->fake()->stats().lastFault.c_str());
        // every RB_DEPTH_BUFFER_BASE_GMEM written is the plan's depth bin, never colour 0's at 0
        const uint32_t baseGmem = legacyRegisterOffset(kChipA730, a6xx::REG_A6XX_RB_DEPTH_BUFFER_BASE_GMEM);
        size_t zero = 0, written = 0;
        const std::vector<uint32_t>& w = rec->last;
        for (size_t i = 0; i < w.size();) {
            const pm4::Header h = pm4::decode(w[i]);
            if (h.kind == pm4::Header::kRegisters && baseGmem >= h.reg && baseGmem < h.reg + h.count) {
                written++;
                zero += w[i + 1 + (baseGmem - h.reg)] == 0;
            }
            i += 1 + h.count;
        }
        if (zero) std::printf("       draw-state %u: %zu of %zu RB_DEPTH_BUFFER_BASE_GMEM writes in the direct stream are 0\n", mode, zero, written);
        CHECK_EQ(zero, size_t(0));
        CHECK(written >= 1u);   // (the tile setup's, before the clears)
    }
}

// A 16-bit depth is its own format wherever it is cleared, and its rows are 128 pixels' multiples (fdl6_tile_alignment):
// cleared in the tiles as a 32-bit float it held another number, and left what was there before in the last tiles of a
// width of, say, 97 or 160 -- holes in every shape tested against it there. In memory and in tiles, one sample and two.
TEST(a730_a_16_bit_depth_is_cleared_as_one) {
    const uint32_t was = render::drawState();
    struct Restore { uint32_t was; ~Restore() { render::setDrawState(was); } } restore{was};
    render::setDrawState(1);
    const Program flat{kernels::a730_tri_flat_vs_air, kernels::a730_tri_flat_fs_air, Linkage{}, "flat"};
    for (const uint32_t width : {84u, 97u, 160u, 828u, 1440u}) for (const uint32_t samples : {1u, 2u, 4u}) for (const bool tiles : {false, true}) {
        RecordingTransport* rec = nullptr;
        Gpu gpu([&] {
            auto t = std::make_unique<RecordingTransport>(std::make_unique<FakeGpu>(false, 0, true, kChipA730.id));
            rec = t.get();
            return t;
        }());
        std::string why;
        auto queue = CommandQueue::make(gpu, &why);
        if (!queue) { CHECK(false); return; }
        TextureDesc c;
        c.width = width;
        c.height = 300;
        c.format = PixelFormat::kBGRA8Unorm;
        c.usage = kTextureUsageRenderTarget | kTextureUsageRead;
        c.samples = samples;
        if (samples > 1) c.type = TextureType::k2DMultisample;
        auto t = Texture::make(gpu, c, &why);
        c.format = PixelFormat::kDepth16Unorm;
        c.usage = kTextureUsageRenderTarget;
        auto ds = Texture::make(gpu, c, &why);
        CHECK(t != nullptr && ds != nullptr);
        if (!t || !ds) return;
        CHECK_EQ(ds->level(0).pitch % (samples == 4 ? 512u : 256u), 0u);
        CHECK(ds->level(0).pitch >= uint64_t(width) * 2 * samples && ds->level(0).pitch < uint64_t(width) * 2 * samples + 512);
        RenderPass a;
        a.color0 = t.get();
        a.load = LoadAction::kClear;
        a.depth = ds.get();
        a.depthLoad = LoadAction::kClear;
        a.clearDepth = 1.0;
        Draw d = a730Whole(width, 300);
        d.depth = DepthState{1, true};
        auto cb = queue->commandBuffer();
        cb->setGmem(tiles);
        cb->setGmemBinning(true);
        CHECK(cb->draw(flat, a, d, {}, {}));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK_EQ(cb->status(), CommandBuffer::kCompleted);
        CHECK_EQ(rec->fake()->stats().faults, 0u);
        if (rec->fake()->stats().faults) std::printf("       %u wide, %u samples, %s: %s\n", width, samples, tiles ? "tiles" : "memory", rec->fake()->stats().lastFault.c_str());
        CHECK_EQ(cb->counts().gmemPasses, tiles ? 1u : 0u);
        // (the clear's word: 1.0 as 16 bits, and nothing past them)
        uint32_t fmt = 0, info = 0, word = 0, clears = 0;
        const std::vector<uint32_t>& w = rec->last;
        for (size_t i = 0; i < w.size();) {
            const pm4::Header h = pm4::decode(w[i]);
            for (uint32_t k = 0; h.kind == pm4::Header::kRegisters && k < h.count; k++) {
                if (h.reg + k == a6xx::REG_A6XX_RB_BLIT_DST_INFO) fmt = (w[i + 1 + k] & a6xx::A6XX_RB_BLIT_DST_INFO_COLOR_FORMAT__MASK) >> a6xx::A6XX_RB_BLIT_DST_INFO_COLOR_FORMAT__SHIFT;
                if (h.reg + k == a6xx::REG_A6XX_RB_BLIT_INFO) info = w[i + 1 + k];
                if (h.reg + k == a6xx::REG_A6XX_RB_BLIT_CLEAR_COLOR_DW0 && (info & a6xx::A6XX_RB_BLIT_INFO_DEPTH)) {
                    clears++, word = w[i + 1 + k];
                    CHECK_EQ(fmt, uint32_t(a6xx::FMT6_16_UNORM));
                    CHECK_EQ(word, 0xffffu);
                }
            }
            i += 1 + h.count;
        }
        CHECK_EQ(clears != 0, tiles);
    }
}

// The low-resolution depth's layout is freedreno's (fdl6_lrz_layout_init), the wallpaper's pass and two more
TEST(a730_lrz_layout_is_freedrenos) {
    render::LrzLayout l;
    CHECK(render::lrzLayout(828, 1792, 2, &l));   // 104 x 448 depths
    CHECK(l.pitch == 128 && l.layer == 128 * 448 * 2 && l.total == l.layer + 0x1800);
    CHECK(render::lrzLayout(84, 84, 1, &l));      // 11 x 11
    CHECK(l.pitch == 32 && l.layer == 32 * 32 * 2);
    CHECK(render::lrzLayout(828, 1792, 4, &l));   // 207 x 448
    CHECK(l.pitch == 224 && l.layer == 224 * 448 * 2);
    CHECK(!render::lrzLayout(8192, 8192, 4, &l));   // (its fast-clear bits do not fit in the GPU's 1024 bytes)
}

// What each kind of draw may do with the low-resolution depth (lrz.hpp): which test it, which write it, which end it
TEST(a730_lrz_is_written_only_by_what_hides_all_behind_it) {
    Rig r;
    std::string why;
    auto t = a730Target(r, 64, 64), t2 = a730Target(r, 64, 64);
    TextureDesc dd;
    dd.width = dd.height = 64;
    dd.format = PixelFormat::kDepth32Float;
    dd.usage = kTextureUsageRenderTarget;
    auto ds = Texture::make(r.gpu, dd, &why);
    CHECK(t != nullptr && t2 != nullptr && ds != nullptr);
    if (!t || !t2 || !ds) return;
    RenderPass a;
    a.color0 = t.get();
    a.depth = ds.get();
    const Program flat{kernels::a730_tri_flat_vs_air, kernels::a730_tri_flat_fs_air, Linkage{}, "flat"};
    const Program fetch{kernels::a730_tri_flat_vs_air, kernels::a730_tri_fb_fs_air, Linkage{}, "fb"};
    Program blend = flat, mask = flat, kill = flat, depthOut = flat, smask = flat;
    blend.blend.enabled = true;
    mask.blend.writeMask = 7;
    kill.fs.hasKill = 1;
    depthOut.fs.depthRegid = 4;
    smask.fs.writesSmask = 1;
    constexpr uint32_t kOn = a6xx::A6XX_GRAS_LRZ_CNTL_ENABLE, kWrite = a6xx::A6XX_GRAS_LRZ_CNTL_LRZ_WRITE;
    enum { kLess = 1, kEqual = 2, kLessEqual = 3, kGreater = 4, kNotEqual = 5, kGreaterEqual = 6, kAlways = 7 };
    StencilState none, kept, written;
    kept.enabled = written.enabled = true;
    kept.front.compare = kept.back.compare = 7;
    written.front.compare = written.back.compare = 7;
    written.front.pass = written.back.pass = 2;   // (Replace)
    StencilState tested = kept;
    tested.front.compare = 3;
    struct Case { const char* what; const Program* p; uint32_t compare; bool write; const StencilState* st; uint32_t want; bool valid; };
    const Case cases[] = {
        {"opaque", &flat, kGreater, true, &none, kOn | kWrite, true},
        {"opaque, less", &flat, kLessEqual, true, &none, kOn | kWrite, true},
        {"tests alone", &flat, kGreaterEqual, false, &none, kOn, true},
        {"no test", &flat, kAlways, false, &none, 0, true},
        {"blended", &blend, kGreater, false, &none, kOn, true},
        {"blended, writes depth", &blend, kGreater, true, &none, 0, false},
        {"fetches", &fetch, kGreater, true, &none, 0, false},
        {"a channel left", &mask, kGreater, true, &none, 0, false},
        {"kills", &kill, kGreater, true, &none, kOn, true},
        {"writes its own depth", &depthOut, kGreater, true, &none, 0, false},
        {"writes its samples", &smask, kGreater, false, &none, 0, true},
        {"always, writes", &flat, kAlways, true, &none, 0, false},
        {"not equal, writes", &flat, kNotEqual, true, &none, 0, false},
        {"equal", &flat, kEqual, true, &none, 0, true},
        {"stencil kept", &flat, kGreater, true, &kept, kOn | kWrite, true},
        {"stencil tested", &flat, kGreater, true, &tested, kOn, true},
        {"stencil written", &flat, kGreater, true, &written, 0, false},
        {"stencil written, no depth", &flat, kGreater, false, &written, 0, true},
    };
    for (const Case& c : cases) {
        render::LrzState s;
        s.valid = true;
        Draw d = a730Whole(64, 64);
        d.depth = DepthState{c.compare, c.write};
        d.stencil = *c.st;
        const uint32_t got = render::lrzDraw(&s, *c.p, a, d);
        if ((got & (kOn | kWrite)) != c.want || s.valid != c.valid) std::printf("       %s: %#x, valid %d\n", c.what, got, s.valid);
        CHECK((got & (kOn | kWrite)) == c.want && s.valid == c.valid);
    }
    // the other direction: a test alone is left out, a write ends it; an attachment the program does not write
    render::LrzState s;
    s.valid = true;
    Draw d = a730Whole(64, 64);
    d.depth = DepthState{kGreater, true};
    CHECK(render::lrzDraw(&s, flat, a, d) != 0 && s.direction == render::kLrzDirGe);
    d.depth = DepthState{kLess, false};
    CHECK(render::lrzDraw(&s, flat, a, d) == 0 && s.valid);
    d.depth = DepthState{kLess, true};
    CHECK(render::lrzDraw(&s, flat, a, d) == 0 && !s.valid);
    d.depth = DepthState{kGreater, true};
    CHECK(render::lrzDraw(&s, flat, a, d) == 0);
    RenderPass two = a;
    two.more[0].texture = t2.get();
    s = render::LrzState{};
    s.valid = true;
    CHECK(render::lrzDraw(&s, flat, two, d) == 0 && !s.valid);
}

// A pass in tiles whose depth is cleared (the wallpaper's: opaque draws one over another) has the low-resolution depth
// cleared before its draws, each tile told where it is, its draws' use of it said, and it flushed and off at the end;
// an icon's (a draw that fetches) has none; setLrz(false) neither. HAKIOS_A730_SUBMIT_RD as above, PREFIX-lrz.rd.
TEST(a730_opaque_pass_with_a_cleared_depth_uses_lrz) {
    const uint32_t was = render::drawState();
    struct Restore { uint32_t was; ~Restore() { render::setDrawState(was); } } restore{was};
    render::setDrawState(1);
    const Program flat{kernels::a730_tri_flat_vs_air, kernels::a730_tri_flat_fs_air, Linkage{}, "flat"};
    const Program fetch{kernels::a730_tri_flat_vs_air, kernels::a730_tri_fb_fs_air, Linkage{}, "fb"};
    for (const int shape : {0, 1, 2, 3}) {   // opaque; opaque with LRZ off; its first draw fetching; opaque, its depth loaded
        RecordingTransport* rec = nullptr;
        Gpu gpu([&] {
            auto t = std::make_unique<RecordingTransport>(std::make_unique<FakeGpu>(false, 0, true, kChipA730.id));
            rec = t.get();
            return t;
        }());
        rec->fake()->setRegroup(false);
        std::string why;
        auto queue = CommandQueue::make(gpu, &why);
        CHECK(queue != nullptr);
        if (!queue) return;
        auto t = a730Target(gpu, 828, 1792);
        TextureDesc dd;
        dd.width = 828;
        dd.height = 1792;
        dd.format = PixelFormat::kDepth32Float;
        dd.usage = kTextureUsageRenderTarget;
        auto ds = Texture::make(gpu, dd, &why);
        CHECK(t != nullptr && ds != nullptr);
        if (!t || !ds) return;
        RenderPass a;
        a.color0 = t.get();
        a.load = LoadAction::kClear;
        a.depth = ds.get();
        a.depthLoad = shape == 3 ? LoadAction::kDontCare : LoadAction::kClear;
        a.clearDepth = 0.0;
        Draw d = a730Whole(828, 1792);
        d.depth = DepthState{4, true};
        auto cb = queue->commandBuffer();
        cb->setGmem(true);
        cb->setGmemBinning(true);
        cb->setLrz(shape != 1);
        for (int i = 0; i < 6; i++) {
            CHECK(cb->draw(shape == 2 && i == 0 ? fetch : flat, a, d, {}, {}));
            a.load = a.depthLoad = LoadAction::kLoad;   // (the encoder's: a Clear is the first draw's alone)
        }
        const char* env = std::getenv("HAKIOS_A730_SUBMIT_RD");
        if (env && shape == 0) rec->path = std::string(env) + "-lrz.rd";
        cb->commit();
        cb->waitUntilCompleted();
        CHECK_EQ(cb->status(), CommandBuffer::kCompleted);
        CHECK_EQ(rec->fake()->stats().faults, 0u);
        if (rec->fake()->stats().faults) std::printf("       shape %d: %s\n", shape, rec->fake()->stats().lastFault.c_str());
        CHECK_EQ(cb->counts().gmemPasses, 1u);
        CHECK_EQ(cb->counts().lrzPasses, shape == 0 ? 1u : 0u);
        // the direct stream: the clear behind a wait for idle and before the binning pass, the flush after the last tile
        size_t clear = 0, flush = 0, binning = 0, tiles = 0, idle = 0, last = 0, clears = 0, flushes = 0;
        uint32_t cntl = ~0u, clearCntl2 = 0, base[2] = {}, clearDepth = ~0u;
        const std::vector<uint32_t>& w = rec->last;
        for (size_t i = 0; i < w.size();) {
            const pm4::Header h = pm4::decode(w[i]);
            if (h.kind == pm4::Header::kRegisters) {
                for (uint32_t k = 0; k < h.count; k++) {
                    const uint32_t reg = h.reg + k, v = w[i + 1 + k];
                    if (reg == a6xx::REG_A6XX_GRAS_LRZ_CNTL) cntl = v;
                    if (reg == gen7::REG_A7XX_GRAS_LRZ_CNTL2 && clears == 0) clearCntl2 = v;
                    if (reg == a6xx::REG_A6XX_GRAS_LRZ_BUFFER_BASE) base[0] = v;
                    if (reg == a6xx::REG_A6XX_GRAS_LRZ_FAST_CLEAR_BUFFER_BASE) base[1] = v;
                    if (reg == gen7::REG_A7XX_GRAS_LRZ_CLEAR_DEPTH_F32) clearDepth = v;
                }
            } else if (h.opcode == gen7::CP_EVENT_WRITE7 && h.count == 1 && (w[i + 1] & 0xff) == a6xx::LRZ_CLEAR) {
                clears++, clear = i;
                idle = last;
            } else if (h.opcode == gen7::CP_EVENT_WRITE7 && h.count == 1 && (w[i + 1] & 0xff) == a6xx::LRZ_FLUSH) {
                flushes++, flush = i;
            } else if (h.opcode == a6xx::CP_WAIT_FOR_IDLE) {
                last = i;
            } else if (h.opcode == a6xx::CP_SET_MARKER && (w[i + 1] & 0xf) == a6xx::RM6_BIN_VISIBILITY) {
                binning = i;
            } else if (h.opcode == a6xx::CP_SET_MARKER && (w[i + 1] & 0xf) == a6xx::RM6_BIN_RENDER_END) {
                tiles = i;
            }
            i += 1 + h.count;
        }
        CHECK_EQ(clears, shape == 0 ? size_t(1) : size_t(0));
        CHECK_EQ(cntl, 0u);   // (off for what follows)
        if (shape != 0) continue;
        CHECK(idle != 0 && idle < clear && clear < binning && binning < tiles && tiles < flush);
        CHECK_EQ(clearCntl2, gen7::A7XX_GRAS_LRZ_CNTL2_DISABLE_ON_WRONG_DIR | gen7::A7XX_GRAS_LRZ_CNTL2_FC_ENABLE);
        CHECK_EQ(clearDepth, 0u);
        CHECK_EQ(base[1] - base[0], 128u * 224u * 2u);
        // the draws, as the fake ran them: each tested and wrote it, in every tile
        CHECK_EQ(rec->fake()->stats().lastDraw.lrzCntl & 3u, 3u);
    }
}

// A pass that mixes programs emitGroupedDraw serves with ones it does not (a stage that runs once a sample: Maps'
// roads, which fetch a multisample target), in sysmem and in tiles: every draw finds in draw-state groups what its
// state written directly gives it, whichever way the draw before it went.
TEST(a730_grouped_draws_around_a_per_sample_one_find_their_own_state) {
    const uint32_t was = render::drawState();
    struct Restore { uint32_t was; ~Restore() { render::setDrawState(was); } } restore{was};
    const Program split{kernels::a730_tri_flat_vs_air, kernels::a730_tri_flat_fs_air, Linkage{}, "split"};
    const Program splitTex{kernels::a730_tri_color_vs_air, kernels::a730_tri_tex_fs_air, Linkage{}, "splitTex"};
    Program sample{kernels::a730_tri_flat_vs_air, kernels::a730_tri_flat_fs_air, Linkage{}, "sample"};
    Program sampleTex{kernels::a730_tri_color_vs_air, kernels::a730_tri_tex_fs_air, Linkage{}, "sampleTex"};
    sample.fs.perSamp = sampleTex.fs.perSamp = 1;
    const Program* const order[] = {&split, &sampleTex, &split, &splitTex, &sample, &splitTex, &sampleTex, &sample, &split, &split, &sampleTex, &splitTex};
    for (bool gmem : {false, true}) {
        std::vector<std::vector<FakeGpu::DrawSnapshot>> runs[2];
        for (uint32_t mode : {0u, 1u}) {
            render::setDrawState(mode);
            FakeGpu* fake = nullptr;
            Gpu gpu([&] { auto f = std::make_unique<FakeGpu>(false, 0, true, kChipA730.id); fake = f.get(); return f; }());
            fake->recordDraws(true);
            std::string why;
            auto queue = CommandQueue::make(gpu, &why);
            auto rt = a730Target(gpu, 64, 64), tex = a730Target(gpu, 32, 32);
            Sampler smp;
            CHECK(queue != nullptr && rt && tex && makeSampler(SamplerDesc{}, &smp, &why));
            Bindings fsb;
            fsb.textures = {tex.get()};
            fsb.samplers = {&smp};
            RenderPass p;
            p.color0 = rt.get();
            p.load = LoadAction::kClear;
            auto cb = queue->commandBuffer();
            cb->setGmem(gmem);
            cb->setGmemMinDraws(0);
            for (const Program* program : order) {
                const bool samples = program == &splitTex || program == &sampleTex;
                CHECK(cb->draw(*program, p, a730Whole(64, 64), {}, samples ? fsb : Bindings{}));
                p.load = LoadAction::kLoad;
            }
            finish(cb);
            if (fake->stats().faults) std::printf("       fake: %s\n", fake->stats().lastFault.c_str());
            CHECK_EQ(fake->stats().faults, 0u);
            CHECK_EQ(cb->counts().passes, 1u);
            CHECK_EQ(cb->counts().gmemPasses, gmem ? 1u : 0u);
            runs[mode].push_back(fake->drawSnapshots());
            CHECK(runs[mode][0].size() >= std::size(order));
        }
        const std::string diff = FakeGpu::compareDraws(runs[0], runs[1]);
        if (!diff.empty()) std::printf("       %s: %s\n", gmem ? "tiles" : "sysmem", diff.c_str());
        CHECK(diff.empty());
    }
}

// OpenGL ES's draw state in groups and in the stream: every draw of a pass that changes one part of it at a time finds
// what the words written out would have given it
TEST(a730_opengl_es_draw_state_in_groups_is_the_streams) {
    const uint32_t was = render::drawState();
    struct Restore { uint32_t was; ~Restore() { render::setDrawState(was); } } restore{was};
    std::vector<std::vector<FakeGpu::DrawSnapshot>> runs[2];
    for (uint32_t mode : {0u, 1u}) {
        render::setDrawState(mode);
        FakeGpu* fake = nullptr;
        Gpu gpu([&] { auto f = std::make_unique<FakeGpu>(false, 0, true, kChipA730.id); fake = f.get(); return f; }());
        fake->recordDraws(true);
        std::string why;
        auto queue = CommandQueue::make(gpu, &why);
        auto rt = a730Target(gpu, 64, 64);
        TextureDesc desc;
        desc.width = desc.height = 64;
        desc.usage = kTextureUsageRenderTarget;
        desc.format = PixelFormat::kDepth32Float;
        auto depth = Texture::make(gpu, desc, &why);
        desc.format = PixelFormat::kStencil8;
        auto stencil = Texture::make(gpu, desc, &why);
        auto indices = newBuffer(gpu, 64, &why);
        CHECK(queue != nullptr && rt && depth && stencil && indices);
        if (!rt || !depth || !stencil || !indices) return;
        const Program flat{kernels::a730_tri_flat_vs_air, kernels::a730_tri_flat_fs_air, Linkage{}, "flat"};
        Program tested = flat;
        tested.alphaTest = true;
        tested.alphaFunc = 6;
        Program gl = flat;
        gl.depthFromMinusOne = true;
        RenderPass p;
        p.color0 = rt.get();
        p.depth = depth.get();
        p.stencil = stencil.get();
        p.load = p.depthLoad = p.stencilLoad = LoadAction::kClear;
        auto cb = queue->commandBuffer();
        cb->setGmem(false);
        Draw d = a730Whole(64, 64);
        d.depth.compare = 3;
        d.depth.write = true;
        d.pointCoordTurns = true;
        auto draw = [&](const Program& program) {
            CHECK(cb->draw(program, p, d, {}, {}));
            p.load = p.depthLoad = p.stencilLoad = LoadAction::kLoad;
        };
        draw(flat);
        d.viewport = Viewport{0, 64, 64, -64, 0, 1};
        draw(flat);
        draw(gl);
        draw(flat);
        d.lineWidth = 3;
        draw(flat);
        d.depthBias = 2;
        draw(flat);
        d.depthBiasSlope = 1;
        draw(flat);
        draw(tested);
        d.alphaReference = 0.25f;
        draw(tested);
        draw(flat);
        d.stencil.enabled = true;
        d.stencil.front = d.stencil.back = StencilFace{7, 0, 0, 2, 0xff, 0xff};
        draw(tested);
        d.provokingLast = true;
        draw(flat);
        d.indexBuffer = indices.get();
        draw(flat);
        d.primitiveRestart = false;
        draw(flat);
        finish(cb);
        if (fake->stats().faults) std::printf("       fake: %s\n", fake->stats().lastFault.c_str());
        CHECK_EQ(fake->stats().faults, 0u);
        CHECK_EQ(cb->counts().passes, 1u);
        runs[mode].push_back(fake->drawSnapshots());
        CHECK_EQ(runs[mode][0].size(), 14u);
    }
    const std::string diff = FakeGpu::compareDraws(runs[0], runs[1]);
    if (!diff.empty()) std::printf("       %s\n", diff.c_str());
    CHECK(diff.empty());
}

// Fills and copies alone set no pipeline up, and must still choose the command thread they run on (the fake counts a fault for a
// packet before that). Buffers over one another in a heap, as graph_test's heap_shared has them on the phone.
TEST(a730_fills_and_copies_run_on_one_thread) {
    Rig r;
    std::string why;
    auto heap = r.buffer(1 << 20);
    auto a = partOf(heap, 0, 64 << 10, &why), b = partOf(heap, 32 << 10, 64 << 10, &why);
    auto back = r.buffer(64 << 10);
    CHECK(a != nullptr && b != nullptr);
    for (unsigned round = 0; round < 3; ++round) {   // (from the second on, in a stream's memory used before)
        auto cb = r.queue->commandBuffer();
        CHECK(cb->fill(*b, 0, 64 << 10, 0x22));
        CHECK(cb->fill(*a, 0, 64 << 10, 0x11));
        CHECK(cb->copy(*b, 0, *back, 0, 64 << 10));
        finish(cb);
        if (r.fake->stats().faults) std::printf("       fake: %s\n", r.fake->stats().lastFault.c_str());
        CHECK_EQ(r.fake->stats().faults, 0u);
        const auto* got = static_cast<const uint8_t*>(back->contents());
        CHECK(got[0] == 0x11 && got[(32 << 10) - 1] == 0x11 && got[32 << 10] == 0x22 && got[(64 << 10) - 1] == 0x22);
    }
    auto copied = r.queue->commandBuffer();
    CHECK(copied->copy(*a, 0, *back, 0, 4096));
    finish(copied);
    finish(r.queue->commandBuffer());   // (and one with nothing in it)
    CHECK_EQ(r.fake->stats().faults, 0u);
}
