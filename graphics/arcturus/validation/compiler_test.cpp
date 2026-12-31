// The compiler inside the driver against the compiler outside it: each tools/kernels/*.ll compiled here must be, field
// for field and word for word, the fixture tools/mesa/ir3-dump.patch had Mesa's ir3_compiler write (validation/fixtures/
// *_air.hpp) -- the texture fields included, which hold the core's walk of the NIR (src/compiler.cpp) to the patch's.
// Without Mesa's libraries in the build (no MESA_BUILD) the compiler is a refusal, and that is checked instead.
#include <atomic>
#include <thread>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

#include "arcturus-engine/compiler.hpp"
#include "arcturus-engine/command.hpp"
#include "arcturus-engine/fake_gpu.hpp"
#include "arcturus-engine/gpu.hpp"
#include "fixtures/argbuf_res_air.hpp"
#include "arcturus-engine/arcturus_engine.h"
#include "fixtures/fill_id_air.hpp"
#include "fixtures/a730/fill_id_air.hpp"
#include "fixtures/a730/clz_id_air.hpp"
#include "fixtures/a730/tex_fill_h_air.hpp"
#include "fixtures/a730/tex_copy_air.hpp"
#include "fixtures/a730/tex_sample_gid_air.hpp"
#include "fixtures/a730/tri_flat_vs_air.hpp"
#include "fixtures/a730/tri_flat_fs_air.hpp"
#include "fixtures/tex_copy_air.hpp"
#include "fixtures/tex_fill_air.hpp"
#include "fixtures/tex_size_h_air.hpp"
#include "fixtures/tg_arg_air.hpp"
#include "fixtures/ib_store_air.hpp"
#include "fixtures/a730/ib_store_air.hpp"
#include "fixtures/ptr_phi_air.hpp"
#include "fixtures/tex_sample_gid_air.hpp"
#include "fixtures/tex_fill_h_air.hpp"
#include "fixtures/tri_dbuf_fs_bc.hpp"
#include "fixtures/tri_dwrite_fs_bc.hpp"
#include "fixtures/ycbcr_rgb_bc.hpp"
#include "fixtures/tri_color_fs_air.hpp"
#include "fixtures/tri_color_vs_air.hpp"
#include "fixtures/tri_flat_fs_air.hpp"
#include "fixtures/tri_cflat_fs_air.hpp"
#include "fixtures/tri_tex_fs_air.hpp"
#include "fixtures/tri_null_fs_air.hpp"
#include "fixtures/tri_mrt_fs_air.hpp"
#include "fixtures/tri_fb_fs_air.hpp"
#include "fixtures/tri_upos_vs_air.hpp"
#include "fixtures/tri_dpos_vs_air.hpp"
#include "fixtures/tri_flat_vs_air.hpp"
#include "arcturus-engine/a6xx.hpp"
#include "test.hpp"

using namespace arcturus::engine;

namespace {
// the bitcode llvm-as made of tools/kernels/NAME.ll (tools/kernels.mk: out/host/kernels/NAME.bc), when it is there
std::vector<uint8_t> bitcodeOf(const char* name) {
    std::vector<uint8_t> bytes;
    std::string path = std::string("out/host/kernels/") + name + ".bc";
    FILE* f = fopen(path.c_str(), "rb");
    if (f == nullptr) return bytes;
    uint8_t buffer[4096];
    size_t n;
    while ((n = fread(buffer, 1, sizeof buffer, f)) > 0) bytes.insert(bytes.end(), buffer, buffer + n);
    fclose(f);
    return bytes;
}

// every field of a Kernel A compiled here against its fixture B, the words included (NAME for the messages)
// but for a kernel that can tell which threadgroup it is in (PLACED): the fixture writer makes its place without the pieces
// a grid may be run in (compiler.cpp: placeInPieces)
void compareKernelFields(const char* name, const Kernel& a, const Kernel& b, bool fragment = false, bool placed = false) {
    if (!placed) {
        CHECK_EQ(a.numWords, b.numWords);
        CHECK(memcmp(a.words, b.words, 4 * std::min(a.numWords, b.numWords)) == 0);
        CHECK_EQ(a.instrlen, b.instrlen);
    }
    CHECK_EQ(a.constlen, b.constlen);
    CHECK_EQ(a.maxReg, b.maxReg);
    CHECK_EQ(a.maxHalfReg, b.maxHalfReg);
    // (ir3_compiler builds its variant with the options zeroed, IR3_SINGLE_ONLY; a fragment stage here may take waves of
    // 128, and these few registers fit twice)
    CHECK_EQ(a.doubleThreadsize, fragment ? true : b.doubleThreadsize);
    CHECK_EQ(a.mergedRegs, b.mergedRegs);
    CHECK_EQ(a.earlyPreamble, b.earlyPreamble);
    CHECK_EQ(a.branchstackHw, b.branchstackHw);
    CHECK_EQ(a.sharedSize, b.sharedSize);
    CHECK_EQ(a.pvtmemSize, b.pvtmemSize);
    CHECK_EQ(a.pvtmemPerWave, b.pvtmemPerWave);
    for (int i = 0; i < 3; i++) CHECK_EQ(a.localSize[i], b.localSize[i]);
    CHECK_EQ(a.localSizeVariable, b.localSizeVariable);
    CHECK_EQ(a.localIdRegid, b.localIdRegid);
    CHECK_EQ(a.workGroupIdRegid, b.workGroupIdRegid);
    CHECK_EQ(a.numImmediates, b.numImmediates);
    CHECK(memcmp(a.immediates, b.immediates, 4 * std::min(a.numImmediates, b.numImmediates)) == 0);
    CHECK_EQ(a.immediatesOffsetVec4, b.immediatesOffsetVec4);
    CHECK_EQ(a.driverParamsOffsetVec4, b.driverParamsOffsetVec4);
    CHECK_EQ(a.numUbos, b.numUbos);
    CHECK_EQ(a.numSsbos, b.numSsbos);
    CHECK_EQ(a.numIbos, b.numIbos);
    CHECK_EQ(a.numSamp, b.numSamp);
    CHECK_EQ(a.numUboRanges, b.numUboRanges);
    for (uint32_t i = 0; i < a.numUboRanges && i < b.numUboRanges; i++) {
        CHECK_EQ(a.uboRanges[i].block, b.uboRanges[i].block);
        CHECK_EQ(a.uboRanges[i].offsetVec4, b.uboRanges[i].offsetVec4);
        CHECK_EQ(a.uboRanges[i].startDword, b.uboRanges[i].startDword);
        CHECK_EQ(a.uboRanges[i].sizeDwords, b.uboRanges[i].sizeDwords);
    }
    CHECK_EQ(a.constantDataOffset, b.constantDataOffset);
    CHECK_EQ(a.constantDataSize, b.constantDataSize);
    CHECK_EQ(a.constantDataUbo, b.constantDataUbo);
    // the texture fields: the compiler's walk of the NIR against the fixture writer's, slot by slot
    for (uint32_t i = 0; i < kMaxTextureSlots; i++) {
        const KernelTexture& x = a.textures[i];
        const KernelTexture& y = b.textures[i];
        bool same = x.kind == y.kind && x.dim == y.dim && x.isArray == y.isArray && x.element == y.element && x.bits == y.bits &&
                    x.read == y.read && x.write == y.write && x.isNull == y.isNull;
        CHECK(same);
        if (!same) {
            std::fprintf(stderr, "  %s: texture slot %u compiled {%u, %u, %u, %u, %u, %u, %u, %u}, fixture {%u, %u, %u, %u, %u, %u, %u, %u}\n", name, i,
                         x.kind, x.dim, x.isArray, x.element, x.bits, x.read, x.write, x.isNull, y.kind, y.dim, y.isArray, y.element, y.bits, y.read,
                         y.write, y.isNull);
        }
    }
    CHECK_EQ(a.numTextureSlots, b.numTextureSlots);
    CHECK_EQ(a.samplerMask, b.samplerMask);
}

// NAME.ll compiled here against its fixture B: every field of the Kernel, the words, and what the compiler reported
// about the resources; NEEDLE is an instruction the listing must carry. Returns the compiled kernel for more checks.
std::unique_ptr<CompiledKernel> compareWithFixture(const char* name, const Kernel& b, const char* entry, const char* needle,
                                                  uint32_t chipId = kChipA635.id) {
    std::vector<uint8_t> bc = bitcodeOf(name);
    // a build with the compiler and no bitcode is a broken build, not a pass
    CHECK(!bc.empty());
    if (bc.empty()) {
        std::printf("       out/host/kernels/%s.bc is missing (make test MESA=1 assembles it)\n", name);
        return nullptr;
    }
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {}, chipId);
    CHECK(k != nullptr);
    if (k == nullptr) {
        std::printf("       %s: %s\n", name, why.c_str());
        return nullptr;
    }
    const Kernel& a = k->kernel;
    CHECK_EQ(k->chipId, chipId);
    compareKernelFields(name, a, b, false, k->freeAxes != 7);
    // the resources the front end reported (what was declared) against what the fixture says the code does with them:
    // a declared texture is the slot's sampled kind, a declared image its image kind, a declared sampler a bit of the mask
    for (const Resource& r : k->resources) {
        if (r.kind == Resource::kTexture || r.kind == Resource::kImage) {
            CHECK(r.index < kMaxTextureSlots);
            if (r.index >= kMaxTextureSlots) continue;
            const KernelTexture& t = b.textures[r.index];
            CHECK_EQ(t.kind, r.kind == Resource::kTexture ? kTexSampled : kTexImage);
            CHECK_EQ(r.textureDim, t.dim);
            CHECK_EQ(r.textureArray, t.isArray);
            CHECK_EQ(r.element, t.element);
            CHECK(!r.nullTexture);
            CHECK(!r.typeName.empty());
        } else if (r.kind == Resource::kSampler) {
            CHECK((b.samplerMask >> r.index) & 1);
            CHECK(!r.inlineSampler);
        }
    }
    CHECK(k->name == entry);
    CHECK(k->listing.find(needle) != std::string::npos);
    return k;
}
}  // namespace

TEST(compiler_without_mesa_refuses_by_name_and_with_it_matches_the_fixture) {
    std::vector<uint8_t> bc = bitcodeOf("fill_id");
    std::string why;
    if (!hasCompiler()) {
        auto k = compileAir(bc.data(), bc.size(), &why);
        CHECK(k == nullptr);
        CHECK(why.find("MESA_BUILD") != std::string::npos);
        std::printf("       (no compiler in this build: the fixture comparison did not run)\n");
        return;
    }
    compareWithFixture("fill_id", kernels::fill_id_air, "fill_id", "stib");
    // and a module that is not a kernel is refused by name, not compiled into something else
    uint8_t garbage[16] = {'B', 'C', 0xc0, 0xde, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    CHECK(compileAir(garbage, sizeof garbage, &why) == nullptr);
    CHECK(why.find("refused") != std::string::npos);
}

TEST(compiler_a730_matches_its_own_compute_fixtures_and_restores_a635_target) {
    if (!hasCompiler()) return;
    CHECK(hasCompiler(kChipA730.id));
    CHECK(!hasCompiler(0x07040001));
    compareWithFixture("fill_id", kernels::a730_fill_id_air, "fill_id", "", kChipA730.id);
    compareWithFixture("clz_id", kernels::a730_clz_id_air, "clz_id", "", kChipA730.id);
    compareWithFixture("tex_fill_h", kernels::a730_tex_fill_h_air, "tex_fill_h", "", kChipA730.id);
    compareWithFixture("tex_copy", kernels::a730_tex_copy_air, "tex_copy", "", kChipA730.id);
    compareWithFixture("tex_sample_gid", kernels::a730_tex_sample_gid_air, "tex_sample_gid", "", kChipA730.id);
    compareWithFixture("fill_id", kernels::fill_id_air, "fill_id", "stib");
    auto bc = bitcodeOf("fill_id");
    std::string why;
    CHECK(compileAir(bc.data(), bc.size(), &why, {}, 0x07040001) == nullptr);
    CHECK(why.find("chip ID") != std::string::npos);
}

// A size query is a tex too (txs), its result an integer whatever the texture holds: the texture's class comes from the
// sample, not from the query that follows it in tex_size_h -- else a half texture is called int and the kernel refused
// for a disagreement with its own declaration (mediaserverd's splitFg_rgba, which samples a texture and asks its size)
TEST(a_size_query_after_a_sample_leaves_the_texture_its_class) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the query typing did not run)\n");
        return;
    }
    auto k = compareWithFixture("tex_size_h", kernels::tex_size_h_air, "tex_size_h", "getsize");
    if (k) {
        CHECK_EQ(k->kernel.textures[0].element, uint8_t(kElemFloat));
        CHECK_EQ(k->kernel.textures[0].kind, uint8_t(kTexSampled));
    }
}

// A [[threadgroup(0)]] argument starts past the kernel's static threadgroup arrays: tg_arg's s[64] is 256 bytes from 0,
// so the argument is at 256 and the dispatch is given 256 + the encoder's length. At 0 (as it was) the two alias.
TEST(a_threadgroup_argument_starts_past_the_static_arrays) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the threadgroup layout did not run)\n");
        return;
    }
    auto k = compareWithFixture("tg_arg", kernels::tg_arg_air, "tg_arg", "l[r1.z+256]");
    if (k) {
        CHECK(k->hasThreadgroupArg);
        CHECK_EQ(k->threadgroupArgBase, 256u);
        CHECK_EQ(k->kernel.sharedSize, 256u);
    }
    // the twin: a kernel with no threadgroup argument says so, and keeps its base at 0
    auto fill = compareWithFixture("tex_fill", kernels::tex_fill_air, "tex_fill", "stib");
    if (fill) CHECK(!fill->hasThreadgroupArg);
}

// An explicit imageblock (QuartzCore's compute blurs): threadgroup memory past the static arrays and its slice store's
// record (48 bytes), an element of 8 bytes (half4) for each thread; the one thread that asks fills the record and the
// threadgroup stores the block at the kernel's end (stl in, ldl and stib out). The dispatch is given imageblockBase +
// max(32, width) * height * 8 bytes.
TEST(an_explicit_imageblock_is_threadgroup_memory_stored_by_a_loop) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the imageblock did not run)\n");
        return;
    }
    auto k = compareWithFixture("ib_store", kernels::ib_store_air, "ib_store", "stl.u16");
    if (k) {
        CHECK_EQ(k->imageblockDataSize, 8u);
        CHECK_EQ(k->imageblockBase, 48u);
        CHECK(!k->hasThreadgroupArg);
        CHECK(k->listing.find("ldl.u16") != std::string::npos);
        CHECK(k->listing.find("stib") != std::string::npos);
    }
    if (hasCompiler(kChipA730.id)) compareWithFixture("ib_store", kernels::a730_ib_store_air, "ib_store", "stl.u16", kChipA730.id);
}

// Pointer phis into one buffer at run-time offsets (a branch's two GEPs, a pointer stepped round a loop) translate:
// the front end carries the offset in a register; it refused both before (tools/air/chosencheck.sh holds the twins
// that are still refused: two buffers, and a loop whose back edge swaps the buffer)
TEST(a_pointer_phi_into_one_buffer_compiles) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the pointer phis did not run)\n");
        return;
    }
    auto k = compareWithFixture("ptr_phi", kernels::ptr_phi_air, "ptr_phi", "ldib");
    if (k) CHECK_EQ(k->kernel.numSsbos, 2u);
}

// The three texture kernels: the fixture writer's walk of the NIR (tools/mesa/ir3-dump.patch) and the core's
// (src/compiler.cpp) must name the same slots, dimensions, element classes, widths and samplers, or the dispatch
// would bind a kernel compiled on the phone otherwise than the one the fixture describes
TEST(compiler_matches_the_texture_fixtures) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the texture fixture comparison did not run)\n");
        return;
    }
    auto fill = compareWithFixture("tex_fill", kernels::tex_fill_air, "tex_fill", "stib.b.typed.2d.u32.4");
    if (fill) {
        // the image is the one resource with a texture kind; c is a constant buffer
        unsigned images = 0, textures = 0, samplers = 0;
        for (const Resource& r : fill->resources) {
            images += r.kind == Resource::kImage;
            textures += r.kind == Resource::kTexture;
            samplers += r.kind == Resource::kSampler;
        }
        CHECK_EQ(images, 1u);
        CHECK_EQ(textures, 0u);
        CHECK_EQ(samplers, 0u);
    }
    auto copy = compareWithFixture("tex_copy", kernels::tex_copy_air, "tex_copy", "isaml");
    if (copy) {
        bool inAt1 = false, outAt0 = false;
        for (const Resource& r : copy->resources) {
            inAt1 = inAt1 || (r.kind == Resource::kTexture && r.index == 1 && r.read && !r.write);
            outAt0 = outAt0 || (r.kind == Resource::kImage && r.index == 0 && r.write);
        }
        CHECK(inAt1);
        CHECK(outAt0);
        CHECK(copy->listing.find("t#1") != std::string::npos);
    }
    auto sample = compareWithFixture("tex_sample_gid", kernels::tex_sample_gid_air, "tex_sample_gid", "saml");
    if (sample) {
        bool samplerAt0 = false;
        for (const Resource& r : sample->resources) samplerAt0 = samplerAt0 || (r.kind == Resource::kSampler && r.index == 0);
        CHECK(samplerAt0);
        CHECK(sample->listing.find("s#0, t#0") != std::string::npos);
    }
    // the half image: the store typed by its VALUE (f16), the slot's class float as declared, 16-bit values
    auto half = compareWithFixture("tex_fill_h", kernels::tex_fill_h_air, "tex_fill_h", "stib.b.typed.2d.f16.4");
    if (half) {
        CHECK_EQ(half->kernel.textures[0].element, uint8_t(kElemFloat));
        CHECK_EQ(half->kernel.textures[0].bits, 16u);
        bool declared = false;
        for (const Resource& r : half->resources) declared = declared || (r.kind == Resource::kImage && r.typeName == "texture2d<half, write>");
        CHECK(declared);
    }
}

// What Apple declared and what the instructions do must name the same class: until 29 October the front end typed
// every texture write by the call's void return type, so a texture2d<half, write> stored u16 and the dispatch refused
// RGBA16Float for it. The compiler refuses such a kernel now, naming both; here the disagreement is made on purpose by
// rewriting the declaration in the module's own bytes (the type name is a plain string in the bitcode's string table).
TEST(compiler_refuses_a_declaration_that_disagrees_with_the_instructions) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("tex_fill_h");
    CHECK(!bc.empty());
    const std::string from = "texture2d<half, write>", to = "texture2d<uint, write>";
    auto it = std::search(bc.begin(), bc.end(), from.begin(), from.end());
    CHECK(it != bc.end());   // the declaration must be there as bytes, or this test checks nothing
    if (it == bc.end()) return;
    std::copy(to.begin(), to.end(), it);
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why);
    CHECK(k == nullptr);
    CHECK(why.find("declares texture 0 as texture2d<uint, write> but its instructions move float values") != std::string::npos);
    if (k != nullptr || why.find("declares texture 0") == std::string::npos) std::printf("       %s\n", why.c_str());
}

// --- the texture kernels a second way: the NIR walk's numbers as the listings predict them, with no fixture in between ---
namespace {
std::unique_ptr<CompiledKernel> compiled(const char* name) {
    std::vector<uint8_t> bc = bitcodeOf(name);
    CHECK(!bc.empty());
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why);
    if (k == nullptr) std::printf("       %s: %s\n", name, why.c_str());
    return k;
}

const Resource* resourceAt(const CompiledKernel& k, Resource::Kind kind, uint32_t index) {
    for (const Resource& r : k.resources) {
        if (r.kind == kind && r.index == index) return &r;
    }
    return nullptr;
}
}  // namespace

TEST(compiler_reads_the_image_only_kernel_off_the_nir) {
    if (!hasCompiler()) return;
    auto k = compiled("tex_fill");
    CHECK(k != nullptr);
    if (k == nullptr) return;
    const Kernel& a = k->kernel;
    CHECK(k->name == "tex_fill");
    CHECK_EQ(a.textures[0].kind, uint8_t(kTexImage));
    CHECK_EQ(a.textures[0].dim, uint8_t(kTexDim2D));
    CHECK_EQ(a.textures[0].isArray, 0u);
    CHECK_EQ(a.textures[0].element, uint8_t(kElemUint));
    CHECK_EQ(a.textures[0].bits, 32u);
    CHECK_EQ(a.textures[0].read, 0u);
    CHECK_EQ(a.textures[0].write, 1u);
    for (uint32_t i = 1; i < kMaxTextureSlots; i++) CHECK_EQ(a.textures[i].kind, uint8_t(kTexNone));
    CHECK_EQ(a.numTextureSlots, 0u);   // no sampled texture: no texture state at all, as Gallium builds none
    CHECK_EQ(a.samplerMask, 0u);
    CHECK_EQ(a.numSsbos, 0u);
    CHECK_EQ(a.numIbos, 1u);           // the image at IBO slot numSsbos + 0 = 0
    CHECK_EQ(a.numSamp, 1u);           // 0 textures + 1 image
    CHECK_EQ(a.numUbos, 0u);           // c is pushed
    CHECK_EQ(a.numUboRanges, 1u);
    CHECK(k->listing.find("stib.b.typed.2d.u32.4") != std::string::npos);
    // the resources carry the same shape, and Apple's declaration beside it
    const Resource* img = resourceAt(*k, Resource::kImage, 0);
    CHECK(img != nullptr);
    if (img != nullptr) {
        CHECK_EQ(img->textureDim, uint8_t(kTexDim2D));
        CHECK_EQ(img->textureArray, 0u);
        CHECK_EQ(img->element, uint8_t(kElemUint));
        CHECK(img->write && !img->read);
        CHECK(!img->nullTexture && !img->inlineSampler);
        CHECK(img->typeName == "texture2d<uint, write>");
    }
    CHECK(resourceAt(*k, Resource::kConstantBuffer, 0) != nullptr);
    CHECK_EQ(k->resources.size(), size_t(2));
}

TEST(compiler_reads_the_copy_kernel_off_the_nir) {
    if (!hasCompiler()) return;
    auto k = compiled("tex_copy");
    CHECK(k != nullptr);
    if (k == nullptr) return;
    const Kernel& a = k->kernel;
    // in [[texture(1)]] is sampled (isaml through the texture table), out [[texture(0)]] is an image (stib through IBO 0)
    CHECK_EQ(a.textures[1].kind, uint8_t(kTexSampled));
    CHECK_EQ(a.textures[1].dim, uint8_t(kTexDim2D));
    CHECK_EQ(a.textures[1].element, uint8_t(kElemUint));
    CHECK_EQ(a.textures[1].bits, 0u);
    CHECK_EQ(a.textures[1].read, 1u);
    CHECK_EQ(a.textures[1].write, 0u);
    CHECK_EQ(a.textures[0].kind, uint8_t(kTexImage));
    CHECK_EQ(a.textures[0].element, uint8_t(kElemUint));
    CHECK_EQ(a.textures[0].bits, 32u);
    CHECK_EQ(a.textures[0].write, 1u);
    CHECK_EQ(a.textures[0].read, 0u);
    CHECK_EQ(a.numTextureSlots, 2u);   // highest sampled index + 1: slot 0 of the texture table is a zero dummy
    CHECK_EQ(a.samplerMask, 0u);       // a txf names s#0 but reads no sampler: the dispatch still loads one zero TEX_SAMP
    CHECK_EQ(a.numSsbos, 0u);
    CHECK_EQ(a.numIbos, 1u);
    CHECK_EQ(a.numSamp, 3u);           // textures_used's last bit (2) + 1 image
    CHECK_EQ(a.numUbos, 0u);
    CHECK(k->listing.find("isaml") != std::string::npos);
    CHECK(k->listing.find("s#0, t#1") != std::string::npos);
    CHECK(k->listing.find("stib.b.typed.2d.u32.4.imm") != std::string::npos);
    const Resource* in = resourceAt(*k, Resource::kTexture, 1);
    const Resource* out = resourceAt(*k, Resource::kImage, 0);
    CHECK(in != nullptr && out != nullptr);
    if (in != nullptr && out != nullptr) {
        CHECK_EQ(in->textureDim, uint8_t(kTexDim2D));
        CHECK_EQ(in->element, uint8_t(kElemUint));
        CHECK(in->read && !in->write);
        CHECK(in->typeName == "texture2d<uint, read>");
        CHECK_EQ(out->textureDim, uint8_t(kTexDim2D));
        CHECK_EQ(out->element, uint8_t(kElemUint));
        CHECK(out->typeName == "texture2d<uint, write>");
    }
}

TEST(compiler_reads_the_sampling_kernel_off_the_nir) {
    if (!hasCompiler()) return;
    auto k = compiled("tex_sample_gid");
    CHECK(k != nullptr);
    if (k == nullptr) return;
    const Kernel& a = k->kernel;
    CHECK_EQ(a.textures[0].kind, uint8_t(kTexSampled));
    CHECK_EQ(a.textures[0].dim, uint8_t(kTexDim2D));
    CHECK_EQ(a.textures[0].isArray, 0u);
    CHECK_EQ(a.textures[0].element, uint8_t(kElemFloat));
    CHECK_EQ(a.textures[0].read, 1u);
    CHECK_EQ(a.textures[0].write, 0u);
    for (uint32_t i = 1; i < kMaxTextureSlots; i++) CHECK_EQ(a.textures[i].kind, uint8_t(kTexNone));
    CHECK_EQ(a.samplerMask, 1u);       // saml s#0
    CHECK_EQ(a.numTextureSlots, 1u);
    CHECK_EQ(a.numSsbos, 1u);          // out [[buffer(0)]]
    CHECK_EQ(a.numIbos, 1u);
    CHECK_EQ(a.numSamp, 1u);
    CHECK_EQ(a.numUbos, 0u);
    CHECK(k->listing.find("saml") != std::string::npos);
    CHECK(k->listing.find("s#0, t#0") != std::string::npos);
    const Resource* tex = resourceAt(*k, Resource::kTexture, 0);
    const Resource* samp = resourceAt(*k, Resource::kSampler, 0);
    const Resource* buf = resourceAt(*k, Resource::kDeviceBuffer, 0);
    CHECK(tex != nullptr && samp != nullptr && buf != nullptr);
    if (tex != nullptr && samp != nullptr) {
        CHECK_EQ(tex->textureDim, uint8_t(kTexDim2D));
        CHECK_EQ(tex->element, uint8_t(kElemFloat));
        CHECK(tex->typeName == "texture2d<float, sample>");
        CHECK(!samp->inlineSampler);
        CHECK(samp->typeName == "sampler");
        CHECK_EQ(samp->textureDim, uint8_t(kTexDimNone));
    }
    CHECK_EQ(k->resources.size(), size_t(3));
}

// --- the vertex and fragment stages ----------------------------------------------------------------------------------------
namespace {
// NAME.ll compiled here as a Stage against its fixture B (tools/mesa/ir3-dump.patch's emit_stage_fields): the Kernel part
// field for field as above, then every field of render.hpp's Stage. Returns the compiled stage, shared, for the link tests.
std::shared_ptr<CompiledStage> compareStageWithFixture(const char* name, const Stage& b, const char* entry, const char* needle,
                                                      uint32_t chipId = kChipA635.id) {
    std::vector<uint8_t> bc = bitcodeOf(name);
    CHECK(!bc.empty());
    if (bc.empty()) {
        std::printf("       out/host/kernels/%s.bc is missing (make test MESA=1 assembles it)\n", name);
        return nullptr;
    }
    std::string why;
    std::shared_ptr<CompiledStage> s = compileStage(bc.data(), bc.size(), &why, {}, 0, nullptr, chipId);
    CHECK(s != nullptr);
    if (s == nullptr) {
        std::printf("       %s: %s\n", name, why.c_str());
        return nullptr;
    }
    const Stage& a = s->stage;
    CHECK_EQ(s->chipId, chipId);
    compareKernelFields(name, a.k, b.k, b.kind == kStageFragment);
    CHECK_EQ(a.kind, b.kind);
    CHECK_EQ(a.numInputs, b.numInputs);
    for (uint32_t i = 0; i < kMaxStageInputs; i++) {
        const StageInput& x = a.inputs[i];
        const StageInput& y = b.inputs[i];
        bool same = x.slot == y.slot && x.regid == y.regid && x.compmask == y.compmask && x.inloc == y.inloc && x.sysval == y.sysval && x.bary == y.bary &&
                    x.flat == y.flat && x.half == y.half;
        CHECK(same);
        if (!same) {
            std::fprintf(stderr, "  %s: input %u compiled {%u, 0x%02x, 0x%x, %u, %u, %u, %u, %u}, fixture {%u, 0x%02x, 0x%x, %u, %u, %u, %u, %u}\n", name, i,
                         x.slot, x.regid, x.compmask, x.inloc, x.sysval, x.bary, x.flat, x.half, y.slot, y.regid, y.compmask, y.inloc, y.sysval, y.bary,
                         y.flat, y.half);
        }
    }
    CHECK_EQ(a.numOutputs, b.numOutputs);
    for (uint32_t i = 0; i < kMaxStageOutputs; i++) {
        const StageOutput& x = a.outputs[i];
        const StageOutput& y = b.outputs[i];
        bool same = x.slot == y.slot && x.regid == y.regid && x.half == y.half && x.pad == y.pad;
        CHECK(same);
        if (!same) {
            std::fprintf(stderr, "  %s: output %u compiled {%u, 0x%02x, %u, %u}, fixture {%u, 0x%02x, %u, %u}\n", name, i, x.slot, x.regid, x.half, x.pad,
                         y.slot, y.regid, y.half, y.pad);
        }
    }
    CHECK_EQ(a.numAttributes, b.numAttributes);
    CHECK_EQ(a.vertexIdRegid, b.vertexIdRegid);
    CHECK_EQ(a.instanceIdRegid, b.instanceIdRegid);
    CHECK_EQ(a.positionRegid, b.positionRegid);
    CHECK_EQ(a.pointSizeRegid, b.pointSizeRegid);
    CHECK_EQ(a.clipMask, b.clipMask);
    CHECK_EQ(a.cullMask, b.cullMask);
    CHECK_EQ(a.writesLayer, b.writesLayer);
    CHECK_EQ(a.writesViewport, b.writesViewport);
    CHECK_EQ(a.totalIn, b.totalIn);
    CHECK_EQ(a.fragCoordRegid, b.fragCoordRegid);
    CHECK_EQ(a.fragcoordCompmask, b.fragcoordCompmask);
    for (uint32_t i = 0; i < kIjCount; i++) CHECK_EQ(a.ijRegid[i], b.ijRegid[i]);
    CHECK_EQ(a.faceRegid, b.faceRegid);
    CHECK_EQ(a.sampleIdRegid, b.sampleIdRegid);
    CHECK_EQ(a.sampleMaskInRegid, b.sampleMaskInRegid);
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        CHECK_EQ(a.colorRegid[i], b.colorRegid[i]);
        CHECK_EQ(a.colorHalf[i], b.colorHalf[i]);
    }
    CHECK_EQ(a.numColorOutputs, b.numColorOutputs);
    CHECK_EQ(a.depthRegid, b.depthRegid);
    CHECK_EQ(a.sampleMaskRegid, b.sampleMaskRegid);
    CHECK_EQ(a.stencilRefRegid, b.stencilRefRegid);
    CHECK_EQ(a.writesPos, b.writesPos);
    CHECK_EQ(a.writesSmask, b.writesSmask);
    CHECK_EQ(a.writesStencilref, b.writesStencilref);
    CHECK_EQ(a.dualSrcBlend, b.dualSrcBlend);
    CHECK_EQ(a.hasKill, b.hasKill);
    CHECK_EQ(a.perSamp, b.perSamp);
    CHECK_EQ(a.readsPrimid, b.readsPrimid);
    CHECK_EQ(a.fbRead, b.fbRead);
    CHECK_EQ(a.needPixlod, b.needPixlod);
    CHECK_EQ(a.needFullQuad, b.needFullQuad);
    CHECK_EQ(a.numSamplerPrefetch, b.numSamplerPrefetch);
    for (uint32_t i = 0; i < kMaxSamplerPrefetch; i++) {
        const SamplerPrefetch& x = a.prefetch[i];
        const SamplerPrefetch& y = b.prefetch[i];
        bool same = x.src == y.src && x.sampId == y.sampId && x.texId == y.texId && x.dst == y.dst && x.wrmask == y.wrmask && x.half == y.half &&
                    x.cmd == y.cmd && x.bindless == y.bindless;
        CHECK(same);
        if (!same) {
            std::fprintf(stderr, "  %s: prefetch %u compiled {0x%02x, %u, %u, 0x%02x, 0x%x, %u, %u, %u}, fixture {0x%02x, %u, %u, 0x%02x, 0x%x, %u, %u, %u}\n", name, i,
                         x.src, x.sampId, x.texId, x.dst, x.wrmask, x.half, x.cmd, x.bindless, y.src, y.sampId, y.texId, y.dst, y.wrmask, y.half, y.cmd, y.bindless);
        }
    }
    CHECK_EQ(a.prefetchEndOfQuad, b.prefetchEndOfQuad);
    // the pads a fixture writes as zeros
    for (uint32_t i = 0; i < 3; i++) CHECK_EQ(a.pad0[i], 0u);
    for (uint32_t i = 0; i < 3; i++) CHECK_EQ(a.pad1[i], 0u);
    for (uint32_t i = 0; i < 2; i++) CHECK_EQ(a.pad2[i], 0u);
    for (uint32_t i = 0; i < 3; i++) CHECK_EQ(a.pad3[i], 0u);
    CHECK(s->name == entry);
    CHECK(s->listing.find(needle) != std::string::npos);
    if (s->listing.find(needle) == std::string::npos) std::printf("       %s: no \"%s\" in the listing\n", name, needle);
    return s;
}

// a copy of a compiled stage to mutate, its Kernel's pointers re-aimed at the copy's own vectors
std::shared_ptr<CompiledStage> copyOf(const std::shared_ptr<CompiledStage>& s) {
    auto c = std::make_shared<CompiledStage>(*s);
    c->stage.k.words = c->words.data();
    c->stage.k.immediates = c->immediates.empty() ? nullptr : c->immediates.data();
    c->stage.k.name = c->name.c_str();
    return c;
}

void expectRefusal(const std::string& got, const char* want) {
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  got      \"%s\"\n  expected \"%s\"\n", got.c_str(), want);
}

// the four stages compiled once for the tests below (each test re-checks it has them)
std::shared_ptr<CompiledStage>& stage(const char* name) {
    static std::shared_ptr<CompiledStage> flatVs, flatFs, colorVs, colorFs;
    if (!std::strcmp(name, "tri_flat_vs")) return flatVs;
    if (!std::strcmp(name, "tri_flat_fs")) return flatFs;
    if (!std::strcmp(name, "tri_color_vs")) return colorVs;
    return colorFs;
}

bool stagesCompiled() {
    bool all = true;
    for (const char* name : {"tri_flat_vs", "tri_flat_fs", "tri_color_vs", "tri_color_fs"}) {
        if (stage(name) == nullptr) {
            std::vector<uint8_t> bc = bitcodeOf(name);
            std::string why;
            if (!bc.empty()) stage(name) = compileStage(bc.data(), bc.size(), &why);
            if (stage(name) == nullptr) std::printf("       %s: %s\n", name, bc.empty() ? "no bitcode" : why.c_str());
        }
        all = all && stage(name) != nullptr;
    }
    CHECK(all);
    return all;
}
}  // namespace

// The four render stages compiled in-process against the fixtures the patched ir3_compiler wrote: the same words, the
// same tables, the same regids -- the fixture writer and compileStage run the same passes in the same order (turnip's)
TEST(compiler_matches_the_stage_fixtures) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the stage fixture comparison did not run)\n");
        return;
    }
    auto flatVs = compareStageWithFixture("tri_flat_vs", kernels::tri_flat_vs_air, "tri_flat_vs", "sel.b32");
    auto flatFs = compareStageWithFixture("tri_flat_fs", kernels::tri_flat_fs_air, "tri_flat_fs", "mov.u32u32 r0.x, 0x3e008081");
    auto colorVs = compareStageWithFixture("tri_color_vs", kernels::tri_color_vs_air, "tri_color_vs", "sel.b32");
    auto colorFs = compareStageWithFixture("tri_color_fs", kernels::tri_color_fs_air, "tri_color_fs", "bary.f");
    // the constant-buffer fragment stage: its pushed range compiled here as the fixture writer wrote it (block 0, 16 dwords at c0)
    auto cflatFs = compareStageWithFixture("tri_cflat_fs", kernels::tri_cflat_fs_air, "tri_cflat_fs", "mov.u32u32 r0.x, c0.x");
    if (cflatFs) {
        CHECK_EQ(cflatFs->stage.k.numUboRanges, 1u);
        CHECK_EQ(cflatFs->stage.k.uboRanges[0].block, 0u);
        CHECK_EQ(cflatFs->stage.k.uboRanges[0].sizeDwords, 16u);
        CHECK_EQ(cflatFs->stage.k.numUbos, 0u);
    }
    // the sampling fragment stage: one texture, one sampler, and the sample made a prefetch (into r0.z, all four
    // components, TEX_PREFETCH_SAM) -- the shape tri_tex_fs.ll was written to produce
    // a constexpr sampler: compiled into the stage's own sampler at the index the front end gave it (0, past the API's
    // none), its words those makeSampler gives Metal's repeat/repeat/clamp-to-edge, nearest, lod [0, 65504]
    {
        std::vector<uint8_t> bc = bitcodeOf("tri_ctex_fs");
        std::string why;
        auto s = bc.empty() ? nullptr : compileStage(bc.data(), bc.size(), &why);
        CHECK(s != nullptr);
        if (s == nullptr) std::printf("       tri_ctex_fs: %s\n", why.c_str());
        if (s != nullptr) {
            CHECK_EQ(s->inlineSamplers.size(), size_t(1));
            SamplerDesc d;
            d.sAddress = 2;
            d.tAddress = 2;
            d.rAddress = 0;
            d.lodMaxClamp = 65504.0f;
            Sampler want;
            CHECK(makeSampler(d, &want, &why));
            if (!s->inlineSamplers.empty()) {
                CHECK_EQ(s->inlineSamplers[0].first, 0u);
                CHECK(memcmp(s->inlineSamplers[0].second.words, want.words, 16) == 0);
            }
            CHECK_EQ(s->stage.k.samplerMask, 1u);
            CHECK_EQ(s->stage.numSamplerPrefetch, 0u);   // a computed coordinate: an ordinary sam
        }
    }
    // vertex pulling from a device buffer: an ldib through IBO 0 of the 3D table
    auto dposVs = compareStageWithFixture("tri_dpos_vs", kernels::tri_dpos_vs_air, "tri_dpos_vs", "ldib");
    if (dposVs) {
        CHECK_EQ(dposVs->stage.k.numSsbos, 1u);
        CHECK_EQ(dposVs->stage.k.numIbos, 1u);
    }
    // vertex pulling from a constant buffer: an ldc through UBO 0, nothing pushed
    auto uposVs = compareStageWithFixture("tri_upos_vs", kernels::tri_upos_vs_air, "tri_upos_vs", "ldc");
    if (uposVs) {
        CHECK_EQ(uposVs->stage.k.numUbos, 1u);
        CHECK_EQ(uposVs->stage.k.numUboRanges, 0u);
    }
    auto texFs = compareStageWithFixture("tri_tex_fs", kernels::tri_tex_fs_air, "tri_tex_fs", "bary.f");
    if (texFs) {
        CHECK_EQ(texFs->stage.k.numTextureSlots, 1u);
        CHECK_EQ(texFs->stage.k.samplerMask, 1u);
        CHECK_EQ(texFs->stage.numSamplerPrefetch, 1u);
        CHECK_EQ(texFs->stage.prefetch[0].dst, 0x02u);
        CHECK_EQ(texFs->stage.prefetch[0].wrmask, 0xfu);
        CHECK_EQ(texFs->stage.prefetch[0].cmd, 1u);
        CHECK_EQ(texFs->stage.colorRegid[0], 0x02u);   // the colour output IS the prefetch's destination
    }
    // the null texture's slot: the 2D sample a prefetch, the 3D one a sam.3d, both through slot 0, which is marked
    auto nullFs = compareStageWithFixture("tri_null_fs", kernels::tri_null_fs_air, "tri_null_fs", "sam.3d");
    if (nullFs) {
        CHECK_EQ(nullFs->stage.k.numTextureSlots, 1u);
        CHECK_EQ(uint32_t(nullFs->stage.k.textures[0].isNull), 1u);
        CHECK_EQ(nullFs->stage.numSamplerPrefetch, 1u);
    }
    // two colour targets: [[color(0)]] in r0, [[color(1)]] in r1, and the pipeline links (MRT is the draw's to serve now)
    auto mrtFs = compareStageWithFixture("tri_mrt_fs", kernels::tri_mrt_fs_air, "tri_mrt_fs", "mov.u32u32 r1.w, 0x3f400000");
    if (mrtFs) {
        CHECK_EQ(mrtFs->stage.numColorOutputs, 2u);
        CHECK_EQ(mrtFs->stage.colorRegid[1], 0x04u);
        if (flatVs) {
            std::string why;
            auto linked = linkProgram(flatVs, mrtFs, PixelFormat::kRGBA8Unorm, &why);
            CHECK(linked != nullptr);
            if (linked == nullptr) std::printf("       %s\n", why.c_str());
            if (linked) CHECK_EQ(linked->program.link.mrtComponents, 0xffu);
        }
    }
    // a framebuffer fetch: lowerFbRead's texel fetch (isaml) of slot 0, marked as colour attachment 0's, the layer and
    // the sample folded to 0, so no VARYING_SLOT_LAYER input and no sample id are left for the draw to refuse
    auto fbFs = compareStageWithFixture("tri_fb_fs", kernels::tri_fb_fs_air, "tri_fb_fs", "isaml (f32)(xyz)");
    if (fbFs) {
        CHECK_EQ(uint32_t(fbFs->stage.fbRead), 1u);
        CHECK_EQ(uint32_t(fbFs->stage.k.textures[0].fbTarget), 1u);
        CHECK_EQ(fbFs->stage.k.numSamp, 1u);
        CHECK_EQ(fbFs->stage.sampleIdRegid, uint32_t(a6xx::kRegidNone));
        bool layer = false;
        for (uint32_t i = 0; i < fbFs->stage.numInputs; i++) layer |= fbFs->stage.inputs[i].slot == 22;   // VARYING_SLOT_LAYER
        CHECK(!layer);
    }
    // the same fetch compiled for a 4x target: txf_ms (isamm) of the sample the stage runs for, from a 2D multisample slot,
    // the stage run once a sample -- not a 2D texel fetch at the pixel, which reads the samples side by side as pixels
    {
        std::vector<uint8_t> bc = bitcodeOf("tri_fb_fs");
        std::string why;
        std::shared_ptr<CompiledStage> s = bc.empty() ? nullptr : compileStage(bc.data(), bc.size(), &why, {}, 0, nullptr, kChipA635.id, 4);
        CHECK(s != nullptr);
        if (s == nullptr) std::printf("       tri_fb_fs for 4 samples: %s\n", why.c_str());
        if (s) {
            CHECK_EQ(uint32_t(s->stage.k.textures[0].fbTarget), 1u);
            CHECK_EQ(uint32_t(s->stage.k.textures[0].dim), uint32_t(kTexDimMS));
            CHECK_EQ(uint32_t(s->stage.perSamp), 1u);
            CHECK(s->stage.sampleIdRegid != uint32_t(a6xx::kRegidNone));
            CHECK(s->listing.find("isamm") != std::string::npos);
            if (s->listing.find("isamm") == std::string::npos) std::printf("%s\n", s->listing.c_str());
        }
        std::shared_ptr<CompiledStage> one = bc.empty() ? nullptr : compileStage(bc.data(), bc.size(), &why, {}, 0, nullptr, kChipA635.id, 1);
        if (one) {
            CHECK_EQ(uint32_t(one->stage.k.textures[0].dim), uint32_t(kTexDim2D));
            CHECK_EQ(uint32_t(one->stage.perSamp), 0u);
        }
    }
    // a framebuffer fetch beside the front end's null texture (CoreAnimation's fixed_frag_lph_cpf): the null slot sits
    // high in the table, and the fetch takes the lowest free slot, not one past the highest -- which ran past 16
    {
        std::vector<uint8_t> bc = bitcodeOf("tri_nullfb_fs");
        std::string why;
        std::shared_ptr<CompiledStage> s = bc.empty() ? nullptr : compileStage(bc.data(), bc.size(), &why);
        CHECK(s != nullptr);
        if (s == nullptr) std::printf("       tri_nullfb_fs: %s\n", why.c_str());
        if (s) {
            int nullSlot = -1, fbSlot = -1;
            for (uint32_t i = 0; i < kMaxTextureSlots; i++) {
                if (s->stage.k.textures[i].kind != kTexSampled) continue;
                if (s->stage.k.textures[i].isNull) nullSlot = int(i);
                if (s->stage.k.textures[i].fbTarget == 1) fbSlot = int(i);
            }
            CHECK(nullSlot >= 0 && fbSlot >= 0 && nullSlot != fbSlot);
            if (!(nullSlot >= 0 && fbSlot >= 0 && nullSlot != fbSlot)) std::printf("       null slot %d, framebuffer slot %d\n", nullSlot, fbSlot);
            CHECK(s->stage.k.numTextureSlots <= kMaxTextureSlots);
        }
    }
    // [[point_coord]]: lowered to a VARYING_SLOT_PNTC input (ir3 has no case for the system value and stops the process),
    // which the link feeds from the point sprite -- PS_REPL S at its first location, T at its second -- with no VS register
    {
        std::vector<uint8_t> bc = bitcodeOf("tri_pntc_fs");
        std::string why;
        std::shared_ptr<CompiledStage> s = bc.empty() ? nullptr : compileStage(bc.data(), bc.size(), &why);
        CHECK(s != nullptr);
        if (s == nullptr) std::printf("       tri_pntc_fs: %s\n", why.c_str());
        if (s && flatVs) {
            int pntc = -1;
            for (uint32_t i = 0; i < s->stage.numInputs; i++) {
                if (s->stage.inputs[i].slot == 25 && s->stage.inputs[i].bary) pntc = int(i);
            }
            CHECK(pntc >= 0);
            auto linked = linkProgram(flatVs, s, PixelFormat::kRGBA8Unorm, &why);
            CHECK(linked != nullptr);
            if (linked == nullptr) std::printf("       %s\n", why.c_str());
            if (linked && pntc >= 0) {
                const uint32_t loc = s->stage.inputs[pntc].inloc;
                const uint32_t mode = linked->program.link.psReplMode[loc / 16] >> ((loc % 16) * 2);
                CHECK_EQ(mode & 0xfu, uint32_t(a6xx::PS_REPL_S | a6xx::PS_REPL_T << 2));
            }
        }
    }
    // OpenGL ES's mediump position, point coordinate and point size: halves narrowed from floats and widened to them, with
    // no integer conversion anywhere (one made every position 1 and more a white pixel, and every point nothing)
    for (const char* name : {"tri_gl_fs", "tri_gl_vs"}) {
        std::vector<uint8_t> bc = bitcodeOf(name);
        std::string why;
        auto s = bc.empty() ? nullptr : compileStage(bc.data(), bc.size(), &why);
        CHECK(s != nullptr);
        if (s == nullptr) std::printf("       %s: %s\n", name, why.c_str());
        if (s == nullptr) continue;
        const bool vertex = name[7] == 'v';
        // (the position itself comes from the hardware in sixteenths, which ir3 converts: cov.u32f32)
        const bool good = vertex ? s->listing.find("; psize: r") != std::string::npos
                                 : s->listing.find("cov.f32f16") != std::string::npos && s->listing.find("cov.u32f16") == std::string::npos;
        CHECK(good);
        if (!good) std::printf("%s\n", s->listing.c_str());
    }
    // ...and for a target whose rows lie the other way up (TurnedScope): another stage where the position is read, which says
    // so and for how many rows it is; the same one where nothing tells the rows apart
    for (const char* name : {"tri_gl_fs", "tri_flat_fs"}) {
        std::vector<uint8_t> bc = bitcodeOf(name);
        std::string why;
        auto plain = bc.empty() ? nullptr : compileStage(bc.data(), bc.size(), &why);
        std::unique_ptr<CompiledStage> turned;
        if (!bc.empty()) {
            TurnedScope rows(64);
            turned = compileStage(bc.data(), bc.size(), &why);
        }
        CHECK(plain != nullptr && turned != nullptr);
        if (plain == nullptr || turned == nullptr) std::printf("       %s: %s\n", name, why.c_str());
        if (plain == nullptr || turned == nullptr) continue;
        const bool reads = name[4] == 'g';
        CHECK_EQ(plain->readsRows, reads);
        CHECK_EQ(plain->turnedRows, 0u);
        CHECK_EQ(turned->turnedRows, reads ? 64u : 0u);
        CHECK_EQ(plain->words != turned->words, reads);
    }
    // a fragment stage's device buffers moved past the vertex stage's (compileStage's iboBase): compiled with base 1,
    // tri_dbuf_fs counts 2 SSBO slots and addresses the second; with base 0 one, and the first
    {
        std::vector<uint8_t> bc = bitcodeOf("tri_dbuf_fs");
        std::string why;
        auto plain = bc.empty() ? nullptr : compileStage(bc.data(), bc.size(), &why);
        auto based = bc.empty() ? nullptr : compileStage(bc.data(), bc.size(), &why, {}, 1);
        CHECK(plain != nullptr && based != nullptr);
        if (plain == nullptr || based == nullptr) std::printf("       tri_dbuf_fs: %s\n", why.c_str());
        if (plain && based) {
            CHECK_EQ(plain->stage.k.numSsbos, 1u);
            CHECK_EQ(plain->iboBase, 0u);
            CHECK_EQ(based->stage.k.numSsbos, 2u);
            CHECK_EQ(based->iboBase, 1u);
            CHECK(plain->listing != based->listing);   // the IBO index in the load is not the same
        }
    }
    // a vertex stage that writes [[point_size]] links with it after the position, and linkProgram's check against
    // ir3_link_shaders (plus turnip's point size) agrees: CoreAnimation's fixed_vert_lph_gen + fixed_frag_lph_cpf was refused
    // by that check once the size was linked
    {
        std::vector<uint8_t> bc = bitcodeOf("tri_pt_vs");
        std::string why;
        std::shared_ptr<CompiledStage> pt = bc.empty() ? nullptr : compileStage(bc.data(), bc.size(), &why);
        CHECK(pt != nullptr);
        if (pt != nullptr && flatFs != nullptr) {
            auto linked = linkProgram(pt, flatFs, PixelFormat::kRGBA8Unorm, &why);
            CHECK(linked != nullptr);
            if (linked == nullptr) std::printf("       %s\n", why.c_str());
            if (linked) CHECK(linked->program.link.psizeLoc != 0xffu);
        }
    }
    // clip distances given as an array, the shape [[clip_distance]] always has in AIR: one and two (VectorKit's elevated
    // fills and strokes, refused once: "an output (clipDistance), declared float, that arrives as an array of 1") and six,
    // which take a second slot. Each has a register, a mask bit a distance and a place after the position; the varying
    // beside the two keeps its own. On both chips.
    for (uint32_t chip : {kChipA635.id, kChipA730.id}) {
        if (!hasCompiler(chip)) continue;
        struct { const char* vs; const char* fs; uint32_t count, positionLoc; } const cases[] = {
            {"tri_clip1_vs", "tri_flat_fs", 1, 0}, {"tri_clip2_vs", "tri_color_fs", 2, 4}, {"tri_clip6_vs", "tri_flat_fs", 6, 0}};
        for (const auto& c : cases) {
            std::vector<uint8_t> vbc = bitcodeOf(c.vs), fbc = bitcodeOf(c.fs);
            std::string why;
            std::shared_ptr<CompiledStage> vs = vbc.empty() ? nullptr : compileStage(vbc.data(), vbc.size(), &why, {}, 0, nullptr, chip);
            std::shared_ptr<CompiledStage> fs = fbc.empty() ? nullptr : compileStage(fbc.data(), fbc.size(), &why, {}, 0, nullptr, chip);
            CHECK(vs != nullptr && fs != nullptr);
            auto linked = vs && fs ? linkProgram(vs, fs, PixelFormat::kRGBA8Unorm, &why) : nullptr;
            CHECK(linked != nullptr);
            if (linked == nullptr) {
                std::printf("       %s: %s\n", c.vs, why.c_str());
                continue;
            }
            const Linkage& l = linked->program.link;
            CHECK_EQ(uint32_t(vs->stage.clipMask), (1u << c.count) - 1);
            CHECK_EQ(uint32_t(vs->stage.cullMask), 0u);
            CHECK_EQ(l.positionLoc, c.positionLoc);
            CHECK_EQ(l.clip0Loc, c.positionLoc + 4);
            CHECK_EQ(l.clip1Loc, c.count > 4 ? c.positionLoc + 8 : 0xffu);
            CHECK_EQ(l.maxLoc, c.positionLoc + 4 + c.count);
            CHECK_EQ(l.clipMask, (1u << c.count) - 1);
        }
    }
    // AIR 2.3 writes no air.address_space on a buffer (MapKit's Clear::clear_vertex was refused at "a buffer in address
    // space 0"): the pointer's own address space says which kind it is. The constant one first, then its device twin,
    // which differs from it in the pointer alone -- a front end defaulting to either kind gets one of them wrong.
    for (const auto& [name, kind] : {std::pair<const char*, Resource::Kind>{"tri_oldcb_vs", Resource::kConstantBuffer}, {"tri_olddb_vs", Resource::kDeviceBuffer}}) {
        std::vector<uint8_t> bc = bitcodeOf(name);
        std::string why;
        std::shared_ptr<CompiledStage> old = bc.empty() ? nullptr : compileStage(bc.data(), bc.size(), &why);
        CHECK(old != nullptr);
        if (old == nullptr) {
            std::printf("       %s: %s\n", name, why.c_str());
            continue;
        }
        CHECK_EQ(old->resources.size(), size_t(1));
        if (!old->resources.empty()) {
            CHECK_EQ(uint32_t(old->resources[0].kind), uint32_t(kind));
            CHECK_EQ(old->resources[0].index, 1u);
        }
        CHECK_EQ(old->stage.k.numSsbos != 0, kind == Resource::kDeviceBuffer);
    }
    stage("tri_flat_vs") = flatVs;
    stage("tri_flat_fs") = flatFs;
    stage("tri_color_vs") = colorVs;
    stage("tri_color_fs") = colorFs;
    // no buffer, texture or sampler in any of them: the first draw's shape
    for (const auto& s : {flatVs, flatFs, colorVs, colorFs}) {
        if (s == nullptr) continue;
        CHECK(s->resources.empty());
        CHECK_EQ(s->stage.k.numUboRanges, 0u);
        CHECK_EQ(s->stage.k.numSsbos, 0u);
        CHECK_EQ(s->stage.k.numUbos, 0u);
        CHECK_EQ(s->stage.k.numTextureSlots, 0u);
    }
    // the varyings' names: the VS side carries the mangled name the front end recorded, VAR0 first; the FS side is
    // left empty because air_shader_info only has air.arg_name ("color") for it, which cannot match the VS's string
    // (src/compiler.cpp says so; air-vs-fs.md's varying-names gap)
    if (colorVs != nullptr) {
        CHECK_EQ(colorVs->varyingNames.size(), size_t(1));
        if (!colorVs->varyingNames.empty()) CHECK(colorVs->varyingNames[0] == "generated(5colorDv4_f)");
    }
    if (flatVs != nullptr) CHECK(flatVs->varyingNames.empty());
    if (colorFs != nullptr) CHECK(colorFs->varyingNames.empty());
    if (flatFs != nullptr) CHECK(flatFs->varyingNames.empty());
}

// a kernel through compileStage and a stage through compileAir: each refused by name, not compiled into the other shape
TEST(compiler_refuses_a_kernel_as_a_stage_and_a_stage_as_a_kernel) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> kernel = bitcodeOf("fill_id"), vertex = bitcodeOf("tri_flat_vs"), fragment = bitcodeOf("tri_color_fs");
    CHECK(!kernel.empty() && !vertex.empty() && !fragment.empty());
    if (kernel.empty() || vertex.empty() || fragment.empty()) return;
    std::string why;
    CHECK(compileStage(kernel.data(), kernel.size(), &why) == nullptr);
    expectRefusal(why, "fill_id is a kernel: use compileAir");
    CHECK(compileAir(vertex.data(), vertex.size(), &why) == nullptr);
    expectRefusal(why, "tri_flat_vs is not a compute kernel; a vertex or fragment function goes through compileStage");
    CHECK(compileAir(fragment.data(), fragment.size(), &why) == nullptr);
    expectRefusal(why, "tri_color_fs is not a compute kernel; a vertex or fragment function goes through compileStage");
    // and a module that is not AIR at all
    uint8_t garbage[16] = {'B', 'C', 0xc0, 0xde, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    CHECK(compileStage(garbage, sizeof garbage, &why) == nullptr);
    CHECK(why.find("the front end refused it") != std::string::npos);
}

// linkProgram over the four: the Linkage air-vs-fs.md worked by hand, held to Mesa's ir3_link_shaders inside
TEST(compiler_links_the_two_programs) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the link did not run)\n");
        return;
    }
    if (!stagesCompiled()) return;
    std::string why;
    auto flat = linkProgram(stage("tri_flat_vs"), stage("tri_flat_fs"), PixelFormat::kRGBA8Unorm, &why);
    CHECK(flat != nullptr);
    if (flat == nullptr) {
        std::printf("       tri_flat: %s\n", why.c_str());
    } else {
        const Linkage& l = flat->program.link;
        CHECK(flat->name == "tri_flat_vs+tri_flat_fs");
        CHECK(std::strcmp(flat->program.name, "tri_flat_vs+tri_flat_fs") == 0);
        CHECK_EQ(flat->program.vs.kind, uint8_t(kStageVertex));
        CHECK_EQ(flat->program.fs.kind, uint8_t(kStageFragment));
        CHECK_EQ(l.cnt, 1u);
        CHECK_EQ(l.maxLoc, 4u);
        CHECK_EQ(l.positionLoc, 0u);
        CHECK_EQ(l.var[0].slot, 0u);
        CHECK_EQ(l.var[0].regid, flat->program.vs.positionRegid);
        CHECK_EQ(l.var[0].compmask, 0xfu);
        CHECK_EQ(l.var[0].loc, 0u);
        for (uint32_t i = 0; i < 4; i++) CHECK_EQ(l.varmask[i], 0u);
        CHECK_EQ(l.mrtComponents, 0xfu);
        // the program's stages are the compiled ones, words and all
        CHECK(flat->program.vs.k.words == stage("tri_flat_vs")->words.data());
        CHECK(flat->vs == stage("tri_flat_vs") && flat->fs == stage("tri_flat_fs"));
    }
    auto color = linkProgram(stage("tri_color_vs"), stage("tri_color_fs"), PixelFormat::kRGBA8Unorm, &why);
    CHECK(color != nullptr);
    if (color == nullptr) {
        std::printf("       tri_color: %s\n", why.c_str());
    } else {
        const Linkage& l = color->program.link;
        CHECK_EQ(l.cnt, 2u);
        CHECK_EQ(l.maxLoc, 8u);
        CHECK_EQ(l.positionLoc, 4u);
        CHECK_EQ(l.var[0].slot, 32u);   // VAR0 at the FS's inloc 0, from the VS's colour register
        CHECK_EQ(l.var[0].regid, color->program.vs.outputs[1].regid);
        CHECK_EQ(l.var[0].compmask, 0xfu);
        CHECK_EQ(l.var[0].loc, 0u);
        CHECK_EQ(l.var[1].slot, 0u);    // the position after it
        CHECK_EQ(l.var[1].regid, color->program.vs.positionRegid);
        CHECK_EQ(l.var[1].compmask, 0xfu);
        CHECK_EQ(l.var[1].loc, 4u);
        CHECK_EQ(l.varmask[0], 0xfu);
        CHECK_EQ(l.varmask[1], 0u);
        for (uint32_t i = 0; i < 8; i++) CHECK_EQ(l.interpMode[i], 0u);
        for (uint32_t i = 0; i < 8; i++) CHECK_EQ(l.psReplMode[i], 0u);
        CHECK_EQ(l.mrtComponents, 0xfu);
    }
    // an unused varying is fine; a varying the VS does not write is not
    auto unused = linkProgram(stage("tri_color_vs"), stage("tri_flat_fs"), PixelFormat::kRGBA8Unorm, &why);
    CHECK(unused != nullptr);
    if (unused != nullptr) CHECK_EQ(unused->program.link.cnt, 1u);
    CHECK(linkProgram(stage("tri_flat_vs"), stage("tri_color_fs"), PixelFormat::kRGBA8Unorm, &why) == nullptr);
    expectRefusal(why, "the fragment stage reads varying slot 32 (VAR0), which the vertex stage does not write");
    // the formats: a float4 into the float formats, not into the integer ones
    CHECK(linkProgram(stage("tri_flat_vs"), stage("tri_flat_fs"), PixelFormat::kRGBA16Float, &why) != nullptr);
    CHECK(linkProgram(stage("tri_flat_vs"), stage("tri_flat_fs"), PixelFormat::kRGBA32Float, &why) != nullptr);
    CHECK(linkProgram(stage("tri_flat_vs"), stage("tri_flat_fs"), PixelFormat::kR32Uint, &why) == nullptr);
    expectRefusal(why, "the fragment stage tri_flat_fs returns floats into R32Uint, which holds integers");
    CHECK(linkProgram(stage("tri_flat_vs"), stage("tri_flat_fs"), PixelFormat::kRGBA32Uint, &why) == nullptr);
    expectRefusal(why, "the fragment stage tri_flat_fs returns floats into RGBA32Uint, which holds integers");
    CHECK(linkProgram(stage("tri_flat_vs"), stage("tri_flat_fs"), PixelFormat(999), &why) == nullptr);
    expectRefusal(why, "pixel format 999 is not served");
    // the stages the wrong way round
    CHECK(linkProgram(stage("tri_flat_fs"), stage("tri_flat_fs"), PixelFormat::kRGBA8Unorm, &why) == nullptr);
    expectRefusal(why, "tri_flat_fs is not a vertex stage");
    CHECK(linkProgram(stage("tri_flat_vs"), stage("tri_flat_vs"), PixelFormat::kRGBA8Unorm, &why) == nullptr);
    expectRefusal(why, "tri_flat_vs is not a fragment stage");
    CHECK(linkProgram(nullptr, stage("tri_flat_fs"), PixelFormat::kRGBA8Unorm, &why) == nullptr);
    expectRefusal(why, "linkProgram needs a vertex and a fragment stage; one is missing");
}

// Each thing the first draw does not serve, made from a compiled stage by one change, and the sentence linkProgram
// refuses it with -- so that every refusal render.hpp names is known to be looked at
TEST(compiler_link_refuses_what_the_first_draw_does_not_serve) {
    if (!hasCompiler()) return;
    if (!stagesCompiled()) return;
    std::string why;
    const auto& vs = stage("tri_flat_vs");
    const auto& fs = stage("tri_flat_fs");
    auto link = [&](const std::shared_ptr<CompiledStage>& v, const std::shared_ptr<CompiledStage>& f, PixelFormat format = PixelFormat::kRGBA8Unorm) {
        return linkProgram(v, f, format, &why);
    };
    // the unchanged pair links: every refusal below is the one change
    CHECK(link(vs, fs) != nullptr);
    auto m = copyOf(vs);
    m->stage.numAttributes = 1;   // attributes link: the vertex descriptor is the draw's to judge
    CHECK(link(m, fs) != nullptr);
    m = copyOf(vs);
    m->stage.k.numSsbos = 1;   // a device buffer links: the draw loads the 3D IBO table (and refuses it unbound)
    CHECK(link(m, fs) != nullptr);
    m = copyOf(fs);
    m->stage.k.numUboRanges = 1;   // a pushed range links: the draw serves it (and refuses it there if nothing is bound)
    CHECK(link(vs, m) != nullptr);
    m = copyOf(fs);
    m->stage.k.numUbos = 1;   // an indexed constant buffer links: the draw loads its UBO descriptor (and refuses it unbound)
    CHECK(link(vs, m) != nullptr);
    m = copyOf(fs);
    m->stage.k.textures[3].kind = kTexSampled;   // a sampled texture links in a fragment stage: the draw binds it
    m->stage.k.numTextureSlots = 4;
    CHECK(link(vs, m) != nullptr);
    m = copyOf(fs);
    m->stage.k.textures[1].kind = kTexImage;   // an image links: the draw puts its storage view in the 3D IBO table
    CHECK(link(vs, m) != nullptr);
    m = copyOf(vs);
    m->stage.k.textures[0].kind = kTexSampled;   // and in a vertex stage (SB6_VS_TEX); an image there links as in the FS
    m->stage.k.numTextureSlots = 1;
    m->stage.k.samplerMask = 1;
    CHECK(link(m, fs) != nullptr);
    m->stage.k.textures[0].kind = kTexImage;
    CHECK(link(m, fs) != nullptr);
    m = copyOf(fs);
    m->stage.numColorOutputs = 2;   // [[color(1)]] counted and not written: a gap, which links (the draw serves gaps)
    CHECK(link(vs, m) != nullptr);
    m = copyOf(fs);
    m->stage.numColorOutputs = 9;
    CHECK(link(vs, m) == nullptr);
    expectRefusal(why, "the fragment stage tri_flat_fs writes 9 colour output(s): 8 at most are served (the draw's rule)");
    m = copyOf(fs);
    m->stage.depthRegid = 0;   // a stage writing depth links: the draw gives its register to the depth test
    CHECK(link(vs, m) != nullptr);
    m = copyOf(fs);
    m->stage.stencilRefRegid = 4;
    CHECK(link(vs, m) == nullptr);
    expectRefusal(why, "the fragment stage tri_flat_fs writes a stencil reference: no stencil attachment is served");
    m = copyOf(fs);
    m->stage.sampleMaskRegid = 4;
    CHECK(link(vs, m) == nullptr);
    expectRefusal(why, "the fragment stage tri_flat_fs writes a sample mask: no multisampling is served");
    m = copyOf(fs);
    m->stage.fbRead = 1;   // a framebuffer fetch is the draw's to serve now (its slot is checked there): the pipeline links
    CHECK(link(vs, m) != nullptr);
    m = copyOf(fs);
    m->stage.perSamp = 1;   // a stage that runs once a sample (one reading a multisample target): the draw sets PER_SAMP_MODE
    CHECK(link(vs, m) != nullptr);
    m = copyOf(fs);
    m->stage.dualSrcBlend = 1;   // links: the draw takes the second colour as the blend's second source
    CHECK(link(vs, m) != nullptr);
    m = copyOf(fs);
    m->stage.readsPrimid = 1;
    CHECK(link(vs, m) == nullptr);
    expectRefusal(why, "the fragment stage tri_flat_fs reads the primitive id: not served");
    m = copyOf(fs);
    m->stage.numSamplerPrefetch = 1;   // a prefetch links: the draw writes its command (and judges its slots there)
    CHECK(link(vs, m) != nullptr);
    // the colour class the other way: an integer output (what a uint4 return reads as) into the float format, and into R32Uint
    m = copyOf(fs);
    m->stage.outputs[0].pad = kElemUint;
    CHECK(link(vs, m) == nullptr);
    expectRefusal(why, "the fragment stage tri_flat_fs returns integers into RGBA8Unorm, which holds floats");
    CHECK(link(vs, m, PixelFormat::kR32Uint) != nullptr);
    // the constant budget: 512 vec4 for the two stages together (ir3_compiler.c:185), the sum at the edge passes
    m = copyOf(vs);
    m->stage.k.constlen = 512 - fs->stage.k.constlen;
    CHECK(link(m, fs) != nullptr);
    m->stage.k.constlen = 512 - fs->stage.k.constlen + 4;
    CHECK(link(m, fs) == nullptr);
    expectRefusal(why, ("the two stages need 516 vec4 of constants together (" + std::to_string(512 - fs->stage.k.constlen + 4) + " + " +
                        std::to_string(fs->stage.k.constlen) + "): the pipeline has 512 (ir3_compiler.c max_const_pipeline)")
                           .c_str());
    // and what render::link refuses comes through with its own sentence
    m = copyOf(vs);
    m->stage.positionRegid = a6xx::kRegidNone;
    CHECK(link(m, fs) == nullptr);
    expectRefusal(why, "tri_flat_vs writes no position: nothing to rasterize");
}

// The pipeline's function constants reach the module: tri_fc_fs's colour is four literals once they are folded, and
// each set of constants gives its own (the .ll's table). "Supplied as zero" and "not supplied" must differ -- the
// guarded constant's is_function_constant_defined says which -- and a constant the module does not declare is ignored.
TEST(compiler_specialises_a_stage_by_the_pipelines_function_constants) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("tri_fc_fs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    // the four mov immediates into r0.x..w, in the listing's own words
    auto colour = [&](const FunctionConstants& c, std::string* error) -> std::vector<std::string> {
        std::string why;
        auto s = compileStage(bc.data(), bc.size(), &why, c);
        if (s == nullptr) {
            *error = why;
            return {};
        }
        std::vector<std::string> out;
        for (const char* r : {"r0.x, ", "r0.y, ", "r0.z, ", "r0.w, "}) {
            size_t at = s->listing.find(std::string("mov.u32u32 ") + r);
            out.push_back(at == std::string::npos ? "?" : s->listing.substr(at + 11 + strlen(r), s->listing.find('\n', at) - at - 11 - strlen(r)));
        }
        return out;
    };
    struct Case {
        FunctionConstants constants;
        std::vector<std::string> want;
        const char* what;
    };
    const Case cases[] = {
        {{}, {"0", "0", "0x3e800000", "0x3e800000"}, "nothing supplied"},
        // (7 / 255 folded as 7 * (1 / 255), which is one ulp above the quotient, 0x3ce0e0e1: the store still makes it 7)
        {{{0, 7}, {1, 1}}, {"0x3ce0e0e2", "0x3f800000", "0x3e800000", "0x3f800000"}, "0 = 7, 1 = true"},
        {{{0, 0}}, {"0", "0x3f800000", "0x3e800000", "0x3e800000"}, "0 = 0"},
        {{{1, 1}, {9, 123}}, {"0", "0", "0x3e800000", "0x3f800000"}, "1 = true, and 9, which the module does not declare"},
    };
    for (const Case& c : cases) {
        std::string error;
        std::vector<std::string> got = colour(c.constants, &error);
        CHECK(error.empty());
        CHECK(got == c.want);
        if (got != c.want) {
            std::printf("       %s: %s", c.what, error.c_str());
            for (const auto& g : got) std::printf(" [%s]", g.c_str());
            std::printf("\n");
        }
    }
}

// clz: the front end's uclz, which ir3 cannot translate -- it reported "Unhandled ALU op: uclz" and ended the process,
// this test binary with it. Compiled now through 31 - ufind_msb, and the words carry no uclz left for ir3 to meet.
TEST(a_kernel_counting_leading_zeros_compiles) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: clz did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("clz_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) std::printf("       %s\n", why.c_str());
}

// A word taken apart into its bytes and put back (bitcast 1 x 32 bits <-> 4 x 8), as mediaserverd's image kernels do:
// the front end refused it and MPS aborted mediaserverd on the refusal, in a loop. It compiles now, through ir3 too.
// simd_is_uniform (air.is_uniform, mediaserverd's CNN kernels): the front end refused it and MPS aborted the
// process. It compiles through ir3 as a vote now; the probe runs it on the GPU.
TEST(a_kernel_asking_whether_a_value_is_uniform_compiles) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("uniform_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) std::printf("       %s\n", why.c_str());
}

// pack_float_to_unorm4x8 over a half4 (air.pack.unorm4x8.v4f16, VideoToolbox's scaler that the live wallpaper runs):
// refused by the front end until now, and ir3 lowers the pack itself; the probe runs it on the GPU.
TEST(a_kernel_packing_halves_into_bytes_compiles) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("pack_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) std::printf("       %s\n", why.c_str());
}

// Whether a texture is there is the GPU's to say, by its size: tex_none asks it of a slot the program may leave empty
// (Portrait's disparityMasks of the person's mask, which was taken for there)
TEST(whether_a_texture_is_bound_is_asked_of_its_size) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the null texture query did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("tex_none");
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {}, 0x07030001);
    CHECK(k != nullptr);
    if (!k) { std::printf("       %s\n", why.c_str()); return; }
    CHECK(k->listing.find("getsize") != std::string::npos);
    CHECK_EQ(k->kernel.textures[1].kind, uint8_t(kTexSampled));
    CHECK_EQ(k->kernel.textures[1].isNull, uint8_t(0));
}

// constant buffers at the top of Metal's table are numbered from 0 for the hardware, and the kernel says which each is
TEST(a_kernels_constant_buffers_are_numbered_without_gaps) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("high_ubo_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    CHECK_EQ(k->kernel.numUbos, 2u);   // (the third is pushed into the constants whole, and needs no descriptor)
    CHECK_EQ(k->kernel.bufferOfUbo(0), 28u);
    CHECK_EQ(k->kernel.bufferOfUbo(1), 29u);
    CHECK_EQ(k->kernel.bufferOfUbo(2), 30u);
}

// a buffer the kernel only reads is told from one it writes, whatever the function constant that closes the read says:
// the dispatch takes it unbound (compute.cpp), as Espresso's convolutions without a bias leave it
TEST(a_kernel_says_which_of_its_buffers_it_only_reads) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("bias_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    for (uint64_t bias : {0, 1}) {
        std::string why;
        auto k = compileAir(bc.data(), bc.size(), &why, {FunctionConstant{0, bias}});
        CHECK(k != nullptr);
        if (k == nullptr) {
            std::printf("       %s\n", why.c_str());
            continue;
        }
        CHECK_EQ(k->kernel.numSsbos, 2u);
        CHECK_EQ(k->kernel.ssboUndeclared, 0u);
        CHECK_EQ(k->kernel.ssboReadOnly, 2u);
    }
}

// a pointer split into a phi per path, each undef over the other's edge (MPS's cnnConvArray_*, which took mediaserverd
// down): the undef is no resource of its own, so the phi is its one defined operand; the probe runs it on the GPU.
TEST(a_kernel_whose_pointer_phis_are_undef_over_an_edge_compiles) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("undef_phi_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) std::printf("       %s\n", why.c_str());
}

// an output declared and never written, ahead of the position (hole_vs, as Resident Evil 4's VSGUI): a hole in ir3's
// output table, slot 0 and no register, which is not the position and not an output to link
TEST(an_unwritten_output_is_not_the_position) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("hole_vs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto s = compileStage(bc.data(), bc.size(), &why);
    CHECK(s != nullptr);
    if (s == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    CHECK(s->stage.positionRegid != a6xx::kRegidNone);
    CHECK_EQ(s->stage.numOutputs, 2u);
    for (uint32_t i = 0; i < s->stage.numOutputs; i++) CHECK(s->stage.outputs[i].regid != a6xx::kRegidNone);
}

// ten constant buffers read at known offsets: ten pushed ranges, past the eight a Kernel held (Resident Evil 4's
// tonemap pushes 11); every one of them kept, with the buffer it comes from
TEST(a_kernel_pushing_ten_constant_ranges_compiles) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("many_ubo_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    CHECK_EQ(k->kernel.numUboRanges, 10u);
    uint32_t seen = 0;
    for (uint32_t i = 0; i < k->kernel.numUboRanges; i++) seen |= 1u << k->kernel.uboRanges[i].block;
    CHECK_EQ(seen, 0x7feu);   // buffers 1 to 10
}

// a SIMD-group ballot (Resident Evil 4's culling passes elect a lane with one): refused by the front end until the
// group's width was the driver's to promise; the probe checks the mask on the GPU
TEST(a_kernel_taking_a_ballot_compiles) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("ballot_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) std::printf("       %s\n", why.c_str());
}

// [[thread_execution_width]] as a kernel input (Resident Evil 4's mainCS): the SIMD-group's width; the probe checks 64
TEST(a_kernel_taking_its_execution_width_compiles) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("width_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) std::printf("       %s\n", why.c_str());
}

// a fragment stage writing [[depth(any)]] (Resident Evil 4's CopyDepthPS): its depth has a register of its own, and the
// stage links with a vertex stage, where it was refused as a depth this did not serve
TEST(a_fragment_stage_writing_depth_compiles_and_links) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> f = bitcodeOf("depth_fs"), v = bitcodeOf("tri_pos_vs");
    CHECK(!f.empty() && !v.empty());
    if (f.empty() || v.empty()) return;
    std::string why;
    std::shared_ptr<CompiledStage> fs = compileStage(f.data(), f.size(), &why), vs = compileStage(v.data(), v.size(), &why);
    CHECK(fs != nullptr && vs != nullptr);
    if (fs == nullptr || vs == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    CHECK(fs->stage.depthRegid != a6xx::kRegidNone);
    CHECK(linkProgram(vs, fs, PixelFormat::kRGBA8Unorm, &why) != nullptr);
}

// a second source colour, [[color(0), index(1)]] (Resident Evil 4's dual-source blends): ir3 takes it as DATA1 and
// marks the stage dual-source, the second colour has a register, and the stage links
TEST(a_dual_source_fragment_stage_compiles_and_links) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> f = bitcodeOf("dual_fs"), v = bitcodeOf("tri_color_vs");
    CHECK(!f.empty() && !v.empty());
    if (f.empty() || v.empty()) return;
    std::string why;
    std::shared_ptr<CompiledStage> fs = compileStage(f.data(), f.size(), &why), vs = compileStage(v.data(), v.size(), &why);
    CHECK(fs != nullptr && vs != nullptr);
    if (fs == nullptr || vs == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    CHECK(fs->stage.dualSrcBlend != 0);
    CHECK(fs->stage.colorRegid[0] != a6xx::kRegidNone && fs->stage.colorRegid[1] != a6xx::kRegidNone);
    CHECK(linkProgram(vs, fs, PixelFormat::kRGBA8Unorm, &why) != nullptr);
}

TEST(a_kernel_taking_a_word_into_bytes_compiles) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: bytes_id did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("bytes_id");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {});
    CHECK(k != nullptr);
    if (k == nullptr) std::printf("       %s\n", why.c_str());
}

// What MTLFunction's -newArgumentEncoderWithBufferIndex: is answered with: argbuf_res's set at [[buffer(0)]] has
// four members, ids 0 to 3, eight bytes apart from 0 (the module's air.struct_type_info). There is no set at
// [[buffer(1)]] -- the function's other buffers are the set's own members, not sets -- and that is refused by name,
// as an index Metal would answer with its assertion. Before this, every such call aborted Resident Evil 4.
// The same layout asked from eight threads at once while kernels compile on them too, as Resident Evil 4 does: every
// answer the single-threaded one. The front end and ir3's compiler object are not reentrant; the layout once ran
// outside the compilers' lock and came back with members missing and set numbers made of garbage.
TEST(argument_buffer_layouts_and_compiles_on_many_threads_agree) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("argbuf_res"), k = bitcodeOf("fill_id");
    CHECK(!bc.empty() && !k.empty());
    if (bc.empty() || k.empty()) return;
    const std::vector<std::pair<uint32_t, uint32_t>> want = {{0, 0}, {1, 8}, {2, 16}, {3, 24}};
    std::atomic<unsigned> wrong{0}, compiled{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 8; i++) {
        threads.emplace_back([&, i] {
            for (int j = 0; j < 12; j++) {
                if ((i + j) % 3 == 0) {
                    std::string why;
                    if (compileAir(k.data(), k.size(), &why, {}) != nullptr) compiled++;
                    continue;
                }
                std::vector<std::pair<uint32_t, uint32_t>> members;
                std::string why;
                if (!argumentBufferLayout(bc.data(), bc.size(), 0, &members, &why) || members != want) wrong++;
            }
        });
    }
    for (auto& t : threads) t.join();
    CHECK_EQ(wrong.load(), 0u);
    CHECK_EQ(compiled.load(), 32u);
}

TEST(the_layout_of_an_argument_buffer_comes_from_the_metadata) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: argument buffer layouts did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("argbuf_res");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::vector<std::pair<uint32_t, uint32_t>> members;
    std::string why;
    CHECK(argumentBufferLayout(bc.data(), bc.size(), 0, &members, &why));
    const std::vector<std::pair<uint32_t, uint32_t>> want = {{0, 0}, {1, 8}, {2, 16}, {3, 24}};
    CHECK(members == want);
    CHECK(!argumentBufferLayout(bc.data(), bc.size(), 1, &members, &why));
    expectRefusal(why, "argbuf_res has no argument buffer at buffer index 1 (its sets: [0]; 4 resources read)");
    // the C API, with arrays shorter than the set: the count says so
    unsigned ids[2] = {9, 9}, offsets[2] = {9, 9};
    CHECK_EQ(arcturus_engine_argument_buffer_layout(bc.data(), bc.size(), 0, ids, offsets, 2), 4);
    CHECK(ids[0] == 0 && ids[1] == 1 && offsets[0] == 0 && offsets[1] == 8);
    CHECK_EQ(arcturus_engine_argument_buffer_layout(bc.data(), bc.size(), 1, ids, offsets, 2), -1);
}

// Argument buffers: argbuf_res takes its output buffer, a sampler and two textures as the members of one set at
// [[buffer(0)]]. The set holds the output's GPU address and the sampler's and textures' resource ids, eight bytes a
// member; bindArgumentBuffers puts each at the index the front end allocated -- the output at buffer 0, which is also
// the set's own Metal index, so the set has to be read from the bindings as given. Twins: the two texture words
// swapped bind the textures swapped; a zero word leaves its slot empty (not the set); a set not bound is refused.
TEST(argument_buffer_members_are_bound_from_the_words_in_their_set) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: argument buffers did not run)\n");
        return;
    }
    auto k = compareWithFixture("argbuf_res", kernels::argbuf_res_air, "argbuf_res", "isam");
    if (!k) return;
    Gpu gpu(std::make_unique<FakeGpu>());
    std::string why;
    auto set = newBuffer(gpu, 64, &why);
    auto out = newBuffer(gpu, 4096, &why);
    TextureDesc td;
    td.format = PixelFormat::kR32Float;
    td.width = td.height = 4;
    auto t0 = Texture::make(gpu, td, &why), t1 = Texture::make(gpu, td, &why);
    Sampler s;
    CHECK(makeSampler(SamplerDesc{}, &s, &why));
    CHECK(set != nullptr && out != nullptr && t0 != nullptr && t1 != nullptr);
    if (set == nullptr || out == nullptr || t0 == nullptr || t1 == nullptr) return;
    uint64_t* w = static_cast<uint64_t*>(set->contents());
    auto encode = [&](uint64_t a, uint64_t b, uint64_t c, uint64_t d) { w[0] = a; w[1] = b; w[2] = c; w[3] = d; };
    auto resolve = [&](Bindings* b, std::string* err) {
        b->buffers = {Binding{set.get(), 0}};
        std::vector<std::shared_ptr<const void>> kept;
        return bindArgumentBuffers(k->resources, b, &kept, err);
    };
    encode(out->gpuAddress() + 64, s.id, t0->resourceId(), t1->resourceId());
    Bindings b;
    CHECK(resolve(&b, &why));
    CHECK(b.buffers.size() >= 1 && b.buffers[0].buffer == out.get() && b.buffers[0].offset == 64);
    CHECK(b.textures.size() >= 2 && b.textures[0] == t0.get() && b.textures[1] == t1.get());
    CHECK(b.samplers.size() >= 1 && b.samplers[0] != nullptr && memcmp(b.samplers[0]->words, s.words, 16) == 0);
    encode(out->gpuAddress(), s.id, t1->resourceId(), t0->resourceId());
    Bindings swapped;
    CHECK(resolve(&swapped, &why));
    CHECK(swapped.textures.size() >= 2 && swapped.textures[0] == t1.get() && swapped.textures[1] == t0.get());
    encode(0, s.id, t0->resourceId(), t1->resourceId());
    Bindings none;
    CHECK(resolve(&none, &why));
    CHECK(none.buffers[0].buffer == nullptr);   // emptied: not the set bound at the same index
    Bindings unbound;
    std::vector<std::shared_ptr<const void>> kept;
    CHECK(!bindArgumentBuffers(k->resources, &unbound, &kept, &why));
    CHECK(why.find("argument buffer 0") != std::string::npos);
}

// compileStage's second compilation without ir3's preamble is taken only when it spills less, or as little with fewer
// registers: CoreAnimation's uber shader's numbers, and the ties and losses that keep the first
// A stage compiled for what its constant buffer holds (KnownBuffer): tri_cflat_fs returns the float4 at [[buffer(0)]];
// compiled for 0.25, 0.5, 0.75, 1 it reads no constant at all and writes those four, while the same function compiled
// without the bytes reads them from c0. Bytes too short for the read leave the read in place.
TEST(a_stage_compiled_for_its_constant_buffer_reads_none_of_it) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the constant buffer's known reads did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("tri_cflat_fs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    const float c[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    KnownBuffer known;
    known.binding = 0;
    known.bytes.assign(reinterpret_cast<const uint8_t*>(c), reinterpret_cast<const uint8_t*>(c) + 16);
    std::string why;
    auto generic = compileStage(bc.data(), bc.size(), &why);
    auto folded = compileStage(bc.data(), bc.size(), &why, {}, 0, &known);
    CHECK(generic != nullptr && folded != nullptr);
    if (generic == nullptr || folded == nullptr) return;
    CHECK(generic->listing.find("c0.x") != std::string::npos);
    CHECK(folded->listing.find("c0.") == std::string::npos);
    CHECK_EQ(folded->stage.k.constlen, 0u);
    CHECK(folded->listing.find("0x3e800000") != std::string::npos || folded->listing.find("0.250000") != std::string::npos);
    // (the twin: twelve bytes do not hold the float4, so it is read as before)
    known.bytes.resize(12);
    auto partial = compileStage(bc.data(), bc.size(), &why, {}, 0, &known);
    CHECK(partial != nullptr && partial->listing.find("c0.x") != std::string::npos);
    // (another binding's bytes are not this buffer's)
    known.bytes.assign(reinterpret_cast<const uint8_t*>(c), reinterpret_cast<const uint8_t*>(c) + 16);
    known.binding = 1;
    auto other = compileStage(bc.data(), bc.size(), &why, {}, 0, &known);
    CHECK(other != nullptr && other->listing.find("c0.x") != std::string::npos);
}

// What a stage's control flow depends on in its constant buffer, and a specialisation that folds that alone: tri_cloop_fs
// adds the float4 at bytes 16 to 31 as many times as the uint at bytes 0 to 3 says. The loop's bound is a control byte,
// the float4 is not; compiled for n = 3 with only the control bytes known, the stage reads the float4 from the buffer
// (c1) and no longer the bound (c0.x) -- and two buffers that differ in the float4 alone are one stage in the cache.
TEST(a_buffers_control_bytes_are_those_its_control_flow_reads) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: no control bytes said)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("tri_cloop_fs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::vector<uint8_t> mask;
    std::string why;
    CHECK(knownBufferControlBytes(bc.data(), bc.size(), {}, 0, 32, &mask, &why));
    if (mask.size() != 32) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    for (size_t i = 0; i < 32; i++) {
        if (i < 4) CHECK_EQ(mask[i], 1u);
        else CHECK_EQ(mask[i], 0u);
    }
    uint8_t bytes[32] = {};
    const uint32_t n = 3;
    const float a[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    memcpy(bytes, &n, 4);
    memcpy(bytes + 16, a, 16);
    KnownBuffer known;
    known.binding = 0;
    known.bytes.assign(bytes, bytes + 32);
    known.fold = mask;
    auto part = compileStage(bc.data(), bc.size(), &why, {}, 0, &known);
    CHECK(part != nullptr);
    if (part == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    CHECK(part->listing.find("c1.") != std::string::npos || part->listing.find("c4") != std::string::npos);   // (the float4, read)
    CHECK(part->listing.find("0x3e800000") == std::string::npos);                                                  // (not folded)
    // every byte known, as before: nothing read at all
    known.fold.clear();
    auto whole = compileStage(bc.data(), bc.size(), &why, {}, 0, &known);
    CHECK(whole != nullptr && whole->stage.k.constlen == 0);
    // the cache's name: the float4 changed, the control bytes not -- one stage; the bound changed -- another
    setenv("ARCTURUS_ENGINE_CACHE_SEED", "/nonexistent", 1);
    known.fold = mask;
    const std::string first = stageCacheFileName(bc.data(), bc.size(), {}, 0, &known);
    known.bytes[16] ^= 0x40;
    CHECK(stageCacheFileName(bc.data(), bc.size(), {}, 0, &known) == first);
    known.bytes[0] = 4;
    CHECK(stageCacheFileName(bc.data(), bc.size(), {}, 0, &known) != first);
    unsetenv("ARCTURUS_ENGINE_CACHE_SEED");
}

// A local array indexed by what the buffer decides is registers read by relative addressing in the function's own stage
// (private memory before scratchToLocal); specialised for the index, its offsets are constants, and the array is values:
// no private memory, no reads of it, the loop it bounds decided (tri_cscratch_fs; CoreAnimation's VfxXgh variants did this at 512 bytes a fiber, ui-perf-plan.md Task 24 step 17).
// With ARCTURUS_ENGINE_KEEP_SCRATCH the same specialisation keeps it, so that the test is seen to reach the private memory.
TEST(a_specialisation_makes_its_constant_indexed_arrays_values) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: nothing specialised)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("tri_cscratch_fs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto own = compileStage(bc.data(), bc.size(), &why, {}, 0, nullptr, kChipA730.id);
    CHECK(own != nullptr);
    if (own == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    CHECK_EQ(own->stage.k.pvtmemSize, 0u);   // (the index unknown: the array in registers, read by relative addressing -- scratchToLocal)
    std::vector<uint8_t> mask;
    CHECK(knownBufferControlBytes(bc.data(), bc.size(), {}, 0, 32, &mask, &why));
    CHECK(mask.size() == 32 && mask[0] == 1);   // (the index is a control byte: an address is computed from it)
    KnownBuffer known;
    known.bytes.assign(32, 0);
    known.bytes[0] = 2;
    known.bytes[16] = 0x80;   // (a: read as before)
    known.fold = mask;
    setenv("ARCTURUS_ENGINE_KEEP_SCRATCH", "1", 1);
    auto kept = compileStage(bc.data(), bc.size(), &why, {}, 0, &known, kChipA730.id);
    unsetenv("ARCTURUS_ENGINE_KEEP_SCRATCH");
    CHECK(kept != nullptr && kept->stage.k.pvtmemSize > 0);
    auto values = compileStage(bc.data(), bc.size(), &why, {}, 0, &known, kChipA730.id);
    CHECK(values != nullptr);
    if (values == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    CHECK_EQ(values->stage.k.pvtmemSize, 0u);
    CHECK(values->listing.find("ldp") == std::string::npos && values->listing.find("stp") == std::string::npos);
    CHECK(values->listing.find("jump") == std::string::npos);   // (the loop's bound known: unrolled)
    if (kept != nullptr) CHECK(values->words.size() <= kept->words.size());
}

// What the draw takes from the cache without compiling (ui-perf-plan.md Task 24 step 17): a function's control bytes and
// a variant, each absent until said or compiled once, then the same as compiled -- and a mask of another length, or a
// damaged mask file, not taken.
TEST(control_bytes_and_a_variant_come_from_the_cache_without_a_compile) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the cache did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("tri_cloop_fs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    char base[] = "/tmp/arcturus-engine-cache-test-XXXXXX";
    CHECK(mkdtemp(base) != nullptr);
    setenv("ARCTURUS_ENGINE_CACHE", base, 1);
    unsetenv("ARCTURUS_ENGINE_CACHE_SEED");
    std::vector<uint8_t> mask, cached;
    std::string why;
    CHECK(!knownBufferControlBytesCached(bc.data(), bc.size(), {}, 0, 32, &cached));
    CHECK(knownBufferControlBytes(bc.data(), bc.size(), {}, 0, 32, &mask, &why));
    CHECK(knownBufferControlBytesCached(bc.data(), bc.size(), {}, 0, 32, &cached));
    CHECK(cached == mask && mask.size() == 32);
    CHECK(!knownBufferControlBytesCached(bc.data(), bc.size(), {}, 0, 16, &cached));   // (another length: another file)
    CHECK(!knownBufferControlBytesCached(bc.data(), bc.size(), {}, 1, 32, &cached));   // (another binding)
    uint8_t bytes[32] = {};
    const uint32_t n = 3;
    memcpy(bytes, &n, 4);
    KnownBuffer known;
    known.bytes.assign(bytes, bytes + 32);
    known.fold = mask;
    CHECK(compileStageCached(bc.data(), bc.size(), {}, 0, &known) == nullptr);
    auto compiled = compileStage(bc.data(), bc.size(), &why, {}, 0, &known);
    CHECK(compiled != nullptr);
    auto loaded = compileStageCached(bc.data(), bc.size(), {}, 0, &known);
    CHECK(loaded != nullptr && compiled != nullptr && loaded->words == compiled->words);
    known.bytes[16] ^= 0x40;   // (a byte that is not a control byte: the same variant)
    CHECK(compileStageCached(bc.data(), bc.size(), {}, 0, &known) != nullptr);
    known.bytes[0] = 4;        // (the loop's bound: not compiled yet)
    CHECK(compileStageCached(bc.data(), bc.size(), {}, 0, &known) == nullptr);
    // a damaged mask file is not believed, and saying the bytes again writes it whole
    std::string fold;
    if (DIR* dir = opendir(base)) {
        while (dirent* e = readdir(dir)) {
            const std::string name = e->d_name;
            if (name.size() > 5 && name.compare(name.size() - 5, 5, ".fold") == 0) fold = std::string(base) + "/" + name;
        }
        closedir(dir);
    }
    CHECK(!fold.empty());
    if (!fold.empty()) {
        CHECK(truncate(fold.c_str(), 20) == 0);
        CHECK(!knownBufferControlBytesCached(bc.data(), bc.size(), {}, 0, 32, &cached));
        CHECK(knownBufferControlBytes(bc.data(), bc.size(), {}, 0, 32, &cached, &why) && cached == mask);
        CHECK(knownBufferControlBytesCached(bc.data(), bc.size(), {}, 0, 32, &cached) && cached == mask);
    }
    unsetenv("ARCTURUS_ENGINE_CACHE");
    if (DIR* dir = opendir(base)) {
        while (dirent* e = readdir(dir)) {
            if (e->d_name[0] != '.') remove((std::string(base) + "/" + e->d_name).c_str());
        }
        closedir(dir);
    }
    rmdir(base);
}

// Three specialisations of one module at once, as the plug-in's three queues start them: one thread translates the
// module and the two others wait for it and take copies (compiler.cpp: translatedAgain), and each comes out with its own
// buffer's values -- a copy that carried another's folded values, or a thread that took a half-made one, would show
// another's constant or none. (A constant the function does not declare makes the module's key one no test has used.)
TEST(specialisations_of_one_module_at_once_each_fold_their_own_buffer) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: no specialisation ran)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("tri_cflat_fs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    const FunctionConstants fresh = {FunctionConstant{97, 0x5eed}};
    const float values[3] = {0.125f, 0.375f, 0.625f};
    std::string listings[3];
    std::vector<std::thread> threads;
    for (int i = 0; i < 3; i++) {
        threads.emplace_back([&, i] {
            const float c[4] = {values[i], values[i], values[i], 1.0f};
            KnownBuffer known;
            known.binding = 0;
            known.bytes.assign(reinterpret_cast<const uint8_t*>(c), reinterpret_cast<const uint8_t*>(c) + 16);
            std::string why;
            auto st = compileStage(bc.data(), bc.size(), &why, fresh, 0, &known);
            listings[i] = st != nullptr ? st->listing : "REFUSED: " + why;
        });
    }
    for (auto& t : threads) t.join();
    const char* hex[3] = {"0x3e000000", "0x3ec00000", "0x3f200000"};
    const char* dec[3] = {"0.125000", "0.375000", "0.625000"};
    for (int i = 0; i < 3; i++) {
        CHECK(listings[i].find("c0.") == std::string::npos);
        CHECK(listings[i].find(hex[i]) != std::string::npos || listings[i].find(dec[i]) != std::string::npos);
        for (int j = 0; j < 3; j++) {
            if (j != i) CHECK(listings[i].find(hex[j]) == std::string::npos && listings[i].find(dec[j]) == std::string::npos);
        }
    }
}

TEST(a_stage_compiled_without_the_preamble_is_taken_only_when_it_spills_less) {
    Kernel with{}, without{};
    with.pvtmemSize = 512, with.maxReg = 47;
    without.pvtmemSize = 0, without.maxReg = 20;
    CHECK(preferWithoutPreamble(with, without));
    without.pvtmemSize = 512, without.maxReg = 47;
    CHECK(!preferWithoutPreamble(with, without));   // the same: the first
    without.maxReg = 40;
    CHECK(preferWithoutPreamble(with, without));    // as much spilled, fewer registers
    without.pvtmemSize = 1024, without.maxReg = 10;
    CHECK(!preferWithoutPreamble(with, without));   // more spilled, whatever its registers
}

// whether a stage writes its device buffers, which decides whether its draws may be replayed tile by tile in GMEM:
// tri_dbuf_fs only reads one, tri_dwrite_fs (its twin) stores into it too
TEST(a_stage_that_writes_its_device_buffers_is_told_from_one_that_reads_them) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the device-buffer writes did not run)\n");
        return;
    }
    std::string why;
    auto reads = compileStage(kernels::tri_dbuf_fs_bc, kernels::tri_dbuf_fs_bc_size, &why);
    CHECK(reads != nullptr);
    auto writes = compileStage(kernels::tri_dwrite_fs_bc, kernels::tri_dwrite_fs_bc_size, &why);
    CHECK(writes != nullptr);
    if (writes == nullptr) std::printf("       %s\n", why.c_str());
    CHECK(reads != nullptr && !reads->writesMemory);
    CHECK(writes != nullptr && writes->writesMemory);
}

// ycbcr_rgb, the window server's conversion of a video's surface: for the A635 and the A730, two textures read, one
// written, the matrix's buffer
TEST(the_ycbcr_conversion_compiles_for_both_gpus) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the YCbCr conversion did not run)\n");
        return;
    }
    for (uint32_t chip : {kChipA635.id, kChipA730.id}) {
        std::string why;
        auto k = compileAir(kernels::ycbcr_rgb_bc, kernels::ycbcr_rgb_bc_size, &why, {}, chip);
        CHECK(k != nullptr);
        if (k == nullptr) std::printf("       %s\n", why.c_str());
        else CHECK(k->resources.size() == 4);
    }
}

// An image in a fragment stage (tri_img_fs stores through [[texture(1)]], as CoreAnimation's inplace_copy_lph through
// its 3): IBO num_ssbos + 1, written (writesMemory), and compiled past the vertex stage's IBOs (iboBase) it moves
// with them -- an FS with images and no buffers too. It links with tri_flat_vs.
TEST(a_fragment_image_compiles_past_the_vertex_stages_ibos) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the fragment image did not compile)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("tri_img_fs"), vsBc = bitcodeOf("tri_flat_vs");
    CHECK(!bc.empty() && !vsBc.empty());
    if (bc.empty() || vsBc.empty()) return;
    std::string why;
    std::shared_ptr<CompiledStage> alone = compileStage(bc.data(), bc.size(), &why);
    CHECK(alone != nullptr);
    if (alone == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    CHECK(alone->writesMemory);
    CHECK_EQ(alone->stage.k.textures[1].kind, uint8_t(kTexImage));
    CHECK(alone->stage.k.textures[1].write != 0);
    CHECK_EQ(alone->stage.k.numSsbos, 0u);
    CHECK_EQ(alone->stage.k.numIbos, 2u);   // texture 0 is no image: slot 0 the draw's hole, slot 1 the image
    std::shared_ptr<CompiledStage> moved = compileStage(bc.data(), bc.size(), &why, {}, 3);
    CHECK(moved != nullptr);
    if (moved == nullptr) return;
    CHECK_EQ(moved->iboBase, 3u);
    CHECK_EQ(moved->stage.k.numSsbos, 3u);
    CHECK_EQ(moved->stage.k.numIbos, 5u);   // the image at 3 + 1
    std::shared_ptr<CompiledStage> vs = compileStage(vsBc.data(), vsBc.size(), &why);
    CHECK(vs != nullptr);
    if (vs == nullptr) return;
    auto linked = linkProgram(vs, alone, PixelFormat::kRGBA8Unorm, &why);
    CHECK(linked != nullptr);
    if (linked == nullptr) std::printf("       %s\n", why.c_str());
    if (linked != nullptr) CHECK((linked->program.ssboWrites & 2) != 0);
}

// The compiled-stage cache (compileStage, ARCTURUS_ENGINE_CACHE and ARCTURUS_ENGINE_CACHE_SEED): a stage compiled once is
// filed in the writable directory and comes back word for word; filed instead in a read-only seed directory (the
// system image's, from an earlier boot) it is found there, after a seed that does not exist, and nothing is compiled
// or written into the writable directory -- the window server's first minute without its 66 to 103 compiles
// A stage that calls a visible function it only declares (linked_fs: `custom_fn.MTL_VISIBLE_FN_REF`, as RenderBox's
// custom effects do) compiles with the function linked by its name, and is refused without it -- by that name, or
// with only a function of another name linked. (components/metal/tools/air/linked_fs.ll runs it on softpipe with air_run.)
TEST(a_stage_that_calls_a_function_it_only_declares_compiles_with_it_linked) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: nothing linked)\n");
        return;
    }
    std::vector<uint8_t> fs = bitcodeOf("linked_fs"), fn = bitcodeOf("linked_fn");
    CHECK(!fs.empty() && !fn.empty());
    if (fs.empty() || fn.empty()) return;
    std::string why;
    CHECK(compileStage(fs.data(), fs.size(), &why) == nullptr);
    CHECK(why.find("links as custom_fn") != std::string::npos);
    {
        LinkedScope scope({LinkedFunction{"custom_fn", fn}});
        why.clear();
        std::shared_ptr<CompiledStage> s = compileStage(fs.data(), fs.size(), &why);
        CHECK(s != nullptr);
        if (s == nullptr) std::printf("       %s\n", why.c_str());
    }
    // a linked function may take the first of the caller's arguments and leave the rest (Waze's effect reads two of the three
    // textures RenderBox passes), but not arguments of other types
    {
        LinkedScope scope({LinkedFunction{"custom_fn", bitcodeOf("linked_fn_first")}});
        why.clear();
        CHECK(compileStage(fs.data(), fs.size(), &why) != nullptr);
        if (!why.empty()) std::printf("       %s\n", why.c_str());
    }
    {
        LinkedScope scope({LinkedFunction{"custom_fn", bitcodeOf("linked_fn_other")}});
        why.clear();
        CHECK(compileStage(fs.data(), fs.size(), &why) == nullptr);
        CHECK(why.find("argument 0 is of another type") != std::string::npos);
    }
    {
        LinkedScope scope({LinkedFunction{"other_fn", fn}});
        why.clear();
        CHECK(compileStage(fs.data(), fs.size(), &why) == nullptr);
        CHECK(why.find("1 linked") != std::string::npos);
    }
}

// The shape of MPS's MPSNDArray kernels (refs.ll): an array of buffers taken as one value, kept in a struct on the stack that
// functions of the module and linked ones are given, and pointers through every kind of phi. Then the number formats those
// kernels compute in (forms.ll). What the two compute is validation/values_check.py's.
TEST(a_kernel_that_keeps_its_buffers_in_a_struct_compiles_with_its_functions_linked) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the references did not run)\n");
        return;
    }
    std::vector<uint8_t> refs = bitcodeOf("refs"), prefix = bitcodeOf("refs_prefix"), forms = bitcodeOf("forms");
    CHECK(!refs.empty() && !prefix.empty() && !forms.empty());
    if (refs.empty() || prefix.empty() || forms.empty()) return;
    std::string why;
    CHECK(compileAir(refs.data(), refs.size(), &why) == nullptr);
    CHECK(why.find("links as prefix") != std::string::npos);
    for (uint32_t chip : {kChipA635.id, kChipA730.id}) {
        if (!hasCompiler(chip)) continue;
        {
            LinkedScope scope({LinkedFunction{"prefix", prefix}});
            why.clear();
            auto k = compileAir(refs.data(), refs.size(), &why, {}, chip);
            CHECK(k != nullptr);
            if (k == nullptr) {
                std::printf("       refs: %s\n", why.c_str());
            } else {
                // the array's three buffers are bound as three, the third written; [[buffer(3)]] is the constants', and
                // [[buffer(5)]], which the kernel may write and never touches, may be left unbound as the two it reads
                CHECK_EQ(k->kernel.numSsbos >= 3u, true);
                CHECK_EQ((k->kernel.ssboReadOnly | k->kernel.ssboUndeclared) & 7u, 3u);
                CHECK_EQ(k->kernel.numSsbos <= 5u || (k->kernel.ssboReadOnly >> 5 & 1) != 0, true);
            }
        }
        why.clear();
        auto k = compileAir(forms.data(), forms.size(), &why, {}, chip);
        CHECK(k != nullptr);
        if (k == nullptr) std::printf("       forms: %s\n", why.c_str());
    }
}

// The same through the C API, as the plug-in makes a compute pipeline with MTLLinkedFunctions
TEST(the_c_api_links_functions_into_a_kernel) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: nothing linked)\n");
        return;
    }
    std::vector<uint8_t> refs = bitcodeOf("refs"), prefix = bitcodeOf("refs_prefix");
    CHECK(!refs.empty() && !prefix.empty());
    if (refs.empty() || prefix.empty()) return;
    const arcturus_engine_linked linked = {"prefix", prefix.data(), prefix.size()};
    arcturus_engine_kernel* k = arcturus_engine_kernel_compile_linked_for_device(nullptr, refs.data(), refs.size(), nullptr, 0, nullptr, &linked, 1);
    CHECK(k != nullptr);
    if (k != nullptr) arcturus_engine_kernel_free(k);
    // (and the link is that pipeline's alone)
    CHECK(arcturus_engine_kernel_compile_bitcode(refs.data(), refs.size()) == nullptr);
}

TEST(a_compiled_stage_comes_back_from_the_cache_and_from_a_seed) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the cache did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("tri_flat_vs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    char base[] = "/tmp/arcturus-engine-cache-test-XXXXXX";
    CHECK(mkdtemp(base) != nullptr);
    const std::string writable = std::string(base) + "/w", seed = std::string(base) + "/seed", other = std::string(base) + "/o";
    for (const std::string& d : {writable, seed, other}) CHECK(mkdir(d.c_str(), 0755) == 0);
    auto files = [](const std::string& d) {
        std::vector<std::string> out;
        if (DIR* dir = opendir(d.c_str())) {
            while (dirent* e = readdir(dir)) {
                if (e->d_name[0] != '.') out.push_back(e->d_name);
            }
            closedir(dir);
        }
        return out;
    };
    std::string why;
    setenv("ARCTURUS_ENGINE_CACHE", writable.c_str(), 1);
    unsetenv("ARCTURUS_ENGINE_CACHE_SEED");
    // (asked for as the cache holds it alone -- compileStageCached, what a draw may wait for -- before it is there: nothing,
    // and nothing compiled or filed)
    CHECK(compileStageCached(bc.data(), bc.size()) == nullptr);
    CHECK(files(writable).empty());
    auto first = compileStage(bc.data(), bc.size(), &why);
    CHECK(first != nullptr);
    const std::vector<std::string> filed = files(writable);
    CHECK_EQ(filed.size(), size_t(1));
    {
        auto cached = compileStageCached(bc.data(), bc.size());
        CHECK(cached != nullptr && first != nullptr && cached->words == first->words);
    }
    auto again = compileStage(bc.data(), bc.size(), &why);
    CHECK(again != nullptr && first != nullptr && again->words == first->words && again->stage.k.numWords == first->stage.k.numWords);
    if (filed.size() == 1) {
        CHECK(rename((writable + "/" + filed[0]).c_str(), (seed + "/" + filed[0]).c_str()) == 0);
        setenv("ARCTURUS_ENGINE_CACHE", other.c_str(), 1);
        setenv("ARCTURUS_ENGINE_CACHE_SEED", (std::string(base) + "/none:" + seed).c_str(), 1);
        auto seeded = compileStage(bc.data(), bc.size(), &why);
        CHECK(seeded != nullptr && first != nullptr && seeded->words == first->words);
        CHECK(files(other).empty());   // found in the seed: not compiled, so not written
        // a seed only, no writable directory: still read
        unsetenv("ARCTURUS_ENGINE_CACHE");
        auto only = compileStage(bc.data(), bc.size(), &why);
        CHECK(only != nullptr && first != nullptr && only->words == first->words);
        // and a damaged stage in the seed is not taken: compiled instead
        FILE* f = fopen((seed + "/" + filed[0]).c_str(), "r+b");
        CHECK(f != nullptr);
        if (f != nullptr) {
            fseek(f, 0, SEEK_END);
            const long n = ftell(f);
            CHECK(ftruncate(fileno(f), n - 3) == 0);
            fclose(f);
        }
        setenv("ARCTURUS_ENGINE_CACHE", other.c_str(), 1);
        auto recompiled = compileStage(bc.data(), bc.size(), &why);
        CHECK(recompiled != nullptr && first != nullptr && recompiled->words == first->words);
        CHECK_EQ(files(other).size(), size_t(1));
    }
    unsetenv("ARCTURUS_ENGINE_CACHE");
    unsetenv("ARCTURUS_ENGINE_CACHE_SEED");
    for (const std::string& d : {writable, seed, other}) {
        for (const std::string& n : files(d)) remove((d + "/" + n).c_str());
        rmdir(d.c_str());
    }
    rmdir(base);
}

// A compute kernel is kept as a stage is (.kernel beside .stage): filed once, however many threads ask for it at once,
// back word for word with its own pointers and everything the dispatch reads; another chip's is another file, and a file
// cut short is compiled again.
TEST(a_compiled_kernel_comes_back_from_the_cache) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the cache did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("tg_arg");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    char base[] = "/tmp/arcturus-engine-cache-test-XXXXXX";
    CHECK(mkdtemp(base) != nullptr);
    auto files = [&] {
        std::vector<std::string> out;
        if (DIR* dir = opendir(base)) {
            while (dirent* e = readdir(dir)) {
                if (e->d_name[0] != '.') out.push_back(std::string(base) + "/" + e->d_name);
            }
            closedir(dir);
        }
        return out;
    };
    unsetenv("ARCTURUS_ENGINE_CACHE");
    unsetenv("ARCTURUS_ENGINE_CACHE_SEED");
    std::string why;
    auto plain = compileAir(bc.data(), bc.size(), &why);   // (no cache: compiled, nothing filed)
    CHECK(plain != nullptr && files().empty());
    setenv("ARCTURUS_ENGINE_CACHE", base, 1);
    std::vector<std::unique_ptr<CompiledKernel>> made(8);
    {
        std::vector<std::thread> threads;
        for (auto& m : made) {
            threads.emplace_back([&bc, &m] {
                std::string w;
                m = compileAir(bc.data(), bc.size(), &w);
            });
        }
        for (std::thread& t : threads) t.join();
    }
    made.push_back(compileAir(bc.data(), bc.size(), &why));
    for (const auto& m : made) {
        CHECK(m != nullptr && plain != nullptr);
        if (m == nullptr || plain == nullptr) continue;
        CHECK(m->words == plain->words && m->immediates == plain->immediates && m->name == plain->name);
        CHECK(m->kernel.words == m->words.data() && m->kernel.numWords == plain->kernel.numWords && m->kernel.name == m->name.c_str());
        CHECK_EQ(m->resources.size(), plain->resources.size());
        CHECK_EQ(m->threadgroupBytes, plain->threadgroupBytes);
        CHECK_EQ(m->hasThreadgroupArg, plain->hasThreadgroupArg);
        CHECK_EQ(m->threadgroupArgBase, plain->threadgroupArgBase);
        CHECK_EQ(m->numThreadgroupArgs, plain->numThreadgroupArgs);
        CHECK_EQ(m->imageblockDataSize, plain->imageblockDataSize);
        CHECK(m->runtimeAddressBindings == plain->runtimeAddressBindings);
    }
    const std::vector<std::string> filed = files();
    CHECK_EQ(filed.size(), size_t(1));
    auto gen7 = compileAir(bc.data(), bc.size(), &why, {}, kChipA730.id);
    CHECK(gen7 != nullptr && gen7->chipId == kChipA730.id);
    CHECK_EQ(files().size(), size_t(2));
    if (filed.size() == 1) {
        CHECK(filed[0].size() > 7 && filed[0].compare(filed[0].size() - 7, 7, ".kernel") == 0);
        CHECK(truncate(filed[0].c_str(), 100) == 0);
        auto again = compileAir(bc.data(), bc.size(), &why);
        CHECK(again != nullptr && plain != nullptr && again->words == plain->words);
    }
    CHECK_EQ(stageCachePrune(), 0u);   // (this build's own)
    unsetenv("ARCTURUS_ENGINE_CACHE");
    for (const std::string& f : files()) remove(f.c_str());
    rmdir(base);
}

// One copy of a stage or a kernel for the process (compileStageShared, compileAirShared): with no cache on the disk too,
// for threads that ask at once, and held a while after the last program is gone; what differs in anything that makes a
// stage is another one. And what takeCompileTiming says of where each came from.
TEST(a_stage_two_programs_use_is_one_copy) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: nothing shared)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("tri_flat_vs"), kernel = bitcodeOf("tg_arg");
    CHECK(!bc.empty() && !kernel.empty());
    if (bc.empty() || kernel.empty()) return;
    unsetenv("ARCTURUS_ENGINE_CACHE");
    unsetenv("ARCTURUS_ENGINE_CACHE_SEED");
    std::string why;
    // (a constant no function here declares: names of this test's own, whatever the tests before it made)
    const FunctionConstants mine = {FunctionConstant{4071, 1}}, others = {FunctionConstant{4071, 2}};
    takeCompileTiming();
    CHECK(compileStageCachedShared(bc.data(), bc.size(), mine) == nullptr);
    std::shared_ptr<const CompiledStage> first = compileStageShared(bc.data(), bc.size(), &why, mine);
    CHECK(first != nullptr);
    CompileTiming t = takeCompileTiming();
    CHECK_EQ(t.compiled, 1u);
    CHECK_EQ(t.fromMemory + t.fromFlash, 0u);
    CHECK(t.compile > 0);
    CHECK(compileStageShared(bc.data(), bc.size(), &why, mine) == first);
    CHECK(compileStageCachedShared(bc.data(), bc.size(), mine) == first);
    t = takeCompileTiming();
    CHECK_EQ(t.fromMemory, 2u);
    CHECK_EQ(t.compiled, 0u);
    CHECK(t.compile == 0);
    const CompiledStage* const was = first.get();
    first.reset();
    CHECK(compileStageShared(bc.data(), bc.size(), &why, mine).get() == was);   // (no program holds it: the table does)
    CHECK(compileStageShared(bc.data(), bc.size(), &why, others).get() != was);
    CHECK(compileStageShared(bc.data(), bc.size(), &why, mine, 1).get() != was);
    auto gen7 = compileStageShared(bc.data(), bc.size(), &why, mine, 0, nullptr, kChipA730.id);
    CHECK(gen7 != nullptr && gen7.get() != was && gen7->chipId == kChipA730.id);
    auto alone = compileStage(bc.data(), bc.size(), &why, mine);   // (one of the caller's own, the same words)
    CHECK(alone != nullptr && alone.get() != was && alone->words == was->words);
    std::vector<std::shared_ptr<const CompiledKernel>> made(8);
    {
        std::vector<std::thread> threads;
        for (auto& m : made) {
            threads.emplace_back([&kernel, &mine, &m] {
                std::string w;
                m = compileAirShared(kernel.data(), kernel.size(), &w, mine);
            });
        }
        for (std::thread& th : threads) th.join();
    }
    for (const auto& m : made) CHECK(m != nullptr && m == made[0]);
    const uint8_t garbage[16] = {1, 2, 3};
    CHECK(compileStageShared(garbage, sizeof garbage, &why) == nullptr);
    CHECK(compileAirShared(garbage, sizeof garbage, &why) == nullptr);
}

// The writable cache cleaned (stageCachePrune): other builds' files of every kind go, this build's stay; a half written
// one goes when it is old; past the limit the longest unused go first; a stage that is read is used; and once a boot.
TEST(the_stage_cache_is_cleaned_of_other_builds_and_kept_to_its_limit) {
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the cache did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("tri_flat_vs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    char base[] = "/tmp/arcturus-engine-cache-test-XXXXXX";
    CHECK(mkdtemp(base) != nullptr);
    setenv("ARCTURUS_ENGINE_CACHE", base, 1);
    unsetenv("ARCTURUS_ENGINE_CACHE_SEED");
    const time_t day = 24 * 60 * 60;
    auto put = [&](const std::string& name, size_t bytes, time_t age) {
        const std::string path = std::string(base) + "/" + name;
        FILE* f = fopen(path.c_str(), "wb");
        CHECK(f != nullptr);
        if (f == nullptr) return;
        const std::string data(bytes, 'x');
        CHECK_EQ(fwrite(data.data(), 1, bytes, f), bytes);
        fclose(f);
        const struct timespec at[2] = {{time(nullptr) - age, 0}, {time(nullptr) - age, 0}};
        CHECK(utimensat(AT_FDCWD, path.c_str(), at, 0) == 0);
    };
    auto there = [&](const std::string& name) { return access((std::string(base) + "/" + name).c_str(), F_OK) == 0; };
    std::string why;
    CHECK(compileStage(bc.data(), bc.size(), &why) != nullptr);
    const std::string stage = stageCacheFileName(bc.data(), bc.size(), {}, 0, nullptr).substr(1), generation = stage.substr(0, 9);
    CHECK(there(stage));
    for (const char* other : {"00000000-a.stage", "00000000-a.kernel", "00000000-a.fold", "0123456789abcdef.stage"}) put(other, 10, 0);
    put("old.1.tmp", 10, day);
    put("new.1.tmp", 10, 0);
    put("notes.txt", 10, day);
    put(generation + "a.fold", 10, day);
    CHECK_EQ(stageCachePrune(), 5u);
    CHECK(there(stage) && there("new.1.tmp") && there("notes.txt") && there(generation + "a.fold"));
    CHECK(!there("00000000-a.fold") && !there("old.1.tmp") && !there("0123456789abcdef.stage"));
    // past the limit: the longest unused first, down to three quarters of it
    put(generation + "1.stage", 400000, 4 * day);
    put(generation + "2.kernel", 400000, 3 * day);
    put(generation + "3.stage", 400000, 2 * day);
    CHECK_EQ(stageCachePrune(1000000), 2u);
    CHECK(!there(generation + "1.stage") && !there(generation + "2.kernel") && there(generation + "3.stage") && there(stage));
    // a stage read after more than a day counts as used now, so it outlives one made later
    const std::string path = std::string(base) + "/" + stage;
    const struct timespec old[2] = {{time(nullptr) - 9 * day, 0}, {time(nullptr) - 9 * day, 0}};
    CHECK(utimensat(AT_FDCWD, path.c_str(), old, 0) == 0);
    CHECK(compileStageCached(bc.data(), bc.size()) != nullptr);
    struct stat st;
    CHECK(stat(path.c_str(), &st) == 0 && time(nullptr) - st.st_mtime < 60);
    CHECK_EQ(stageCachePrune(300000), 1u);   // (the 400000 bytes, two days old: enough)
    CHECK(there(stage) && there(generation + "a.fold") && !there(generation + "3.stage"));
    // once a boot, whoever asks; the next boot again
    put("00000000-b.stage", 10, 0);
    CHECK_EQ(stageCachePruneOnce("boot-1"), 1u);
    put("00000000-c.stage", 10, 0);
    CHECK_EQ(stageCachePruneOnce("boot-1"), 0u);
    CHECK(there("00000000-c.stage"));
    CHECK_EQ(stageCachePruneOnce("boot-2"), 1u);
    unsetenv("ARCTURUS_ENGINE_CACHE");
    if (DIR* dir = opendir(base)) {
        while (dirent* e = readdir(dir)) remove((std::string(base) + "/" + e->d_name).c_str());
        closedir(dir);
    }
    rmdir(base);
}

TEST(a_cached_stage_that_does_not_hold_together_is_compiled_again) {
    // The cache's files are read back as they lie: a count that its file cannot hold (four billion words) was a vector
    // resized to it before anything was checked, and a Stage past compileStage's limits (1000 inputs, which the draw
    // walks in an array of 34) was handed to the draw. Each is compiled again now, as is a file that someone other than
    // this user or root may write.
    if (!hasCompiler()) {
        std::printf("       (no compiler in this build: the cache did not run)\n");
        return;
    }
    std::vector<uint8_t> bc = bitcodeOf("tri_flat_vs");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    char base[] = "/tmp/arcturus-engine-cache-test-XXXXXX";
    CHECK(mkdtemp(base) != nullptr);
    setenv("ARCTURUS_ENGINE_CACHE", base, 1);
    unsetenv("ARCTURUS_ENGINE_CACHE_SEED");
    std::string why;
    auto first = compileStage(bc.data(), bc.size(), &why);
    CHECK(first != nullptr);
    std::string file;
    if (DIR* dir = opendir(base)) {
        while (dirent* e = readdir(dir)) {
            if (e->d_name[0] != '.') file = std::string(base) + "/" + e->d_name;
        }
        closedir(dir);
    }
    CHECK(!file.empty());
    // the file as compileStage wrote it, with N bytes at AT replaced
    auto patched = [&](long at, const void* bytes, size_t n) {
        FILE* f = fopen(file.c_str(), "r+b");
        CHECK(f != nullptr);
        if (f == nullptr) return;
        CHECK(fseek(f, at, SEEK_SET) == 0);
        CHECK_EQ(fwrite(bytes, 1, n, f), n);
        fclose(f);
    };
    const long words = long(8 + sizeof(Stage));                       // (the magic, the chip, the Stage, then the words' count)
    const long inputs = long(8 + offsetof(Stage, numInputs));
    if (first != nullptr && !file.empty()) {
        const uint32_t huge = 0xfffffff0u, many = 1000;
        patched(words, &huge, 4);
        auto a = compileStage(bc.data(), bc.size(), &why);
        CHECK(a != nullptr && a->words == first->words);
        patched(inputs, &many, 4);
        auto b = compileStage(bc.data(), bc.size(), &why);
        CHECK(b != nullptr && b->stage.numInputs == first->stage.numInputs && b->words == first->words);
        // a stage with a name of its own, good in every other way, in a file others may write: not taken
        auto c = compileStage(bc.data(), bc.size(), &why);   // (from the file written just now)
        CHECK(c != nullptr && c->name == first->name);
        // (the file ends with the name and the listing, each after its length)
        struct stat st;
        CHECK(stat(file.c_str(), &st) == 0);
        const long at = long(st.st_size) - long(first->listing.size()) - 4 - long(first->name.size());
        CHECK(!first->name.empty());
        if (!first->name.empty()) {
            const char other = first->name[0] == 'x' ? 'y' : 'x';
            patched(at, &other, 1);
            auto mine = compileStage(bc.data(), bc.size(), &why);
            CHECK(mine != nullptr && mine->name != first->name);   // (this user's own file: taken, the name with it)
            CHECK(chmod(file.c_str(), 0666) == 0);
            auto open = compileStage(bc.data(), bc.size(), &why);
            CHECK(open != nullptr && open->name == first->name);
        }
    }
    unsetenv("ARCTURUS_ENGINE_CACHE");
    if (DIR* dir = opendir(base)) {
        while (dirent* e = readdir(dir)) {
            if (e->d_name[0] != '.') remove((std::string(base) + "/" + e->d_name).c_str());
        }
        closedir(dir);
    }
}

TEST(compiler_a730_graphics_fixtures_and_cross_chip_cache_are_separate) {
    if (!hasCompiler()) return;
    auto vs = compareStageWithFixture("tri_flat_vs", kernels::a730_tri_flat_vs_air, "tri_flat_vs", "", kChipA730.id);
    auto fs = compareStageWithFixture("tri_flat_fs", kernels::a730_tri_flat_fs_air, "tri_flat_fs", "", kChipA730.id);
    auto bc = bitcodeOf("tri_flat_vs");
    if (bc.empty()) return;
    std::string why;
    auto old = compileStage(bc.data(), bc.size(), &why);
    CHECK(linkProgram(std::move(old), fs, PixelFormat::kRGBA8Unorm, &why) == nullptr);
    CHECK(why.find("same chip ID") != std::string::npos);

    char base[] = "/tmp/arcturus-engine-chip-cache-XXXXXX";
    if (mkdtemp(base) == nullptr) { CHECK(false); return; }
    const char* prior = getenv("ARCTURUS_ENGINE_CACHE");
    const bool hadPrior = prior != nullptr;
    const std::string saved = prior ? prior : "";
    setenv("ARCTURUS_ENGINE_CACHE", base, 1);
    auto a = compileStage(bc.data(), bc.size(), &why);
    auto b = compileStage(bc.data(), bc.size(), &why, {}, 0, nullptr, kChipA730.id);
    auto again = compileStage(bc.data(), bc.size(), &why, {}, 0, nullptr, kChipA730.id);
    CHECK(a != nullptr && b != nullptr && again != nullptr);
    if (a && b && again) {
        CHECK_EQ(a->chipId, kChipA635.id);
        CHECK_EQ(b->chipId, kChipA730.id);
        CHECK_EQ(again->chipId, kChipA730.id);
        CHECK(b->words == again->words);
    }
    unsigned count = 0;
    if (DIR* dir = opendir(base)) {
        while (dirent* entry = readdir(dir)) {
            if (entry->d_name[0] == '.') continue;
            ++count;
            remove((std::string(base) + "/" + entry->d_name).c_str());
        }
        closedir(dir);
    }
    CHECK_EQ(count, 2u);
    if (hadPrior) setenv("ARCTURUS_ENGINE_CACHE", saved.c_str(), 1);
    else unsetenv("ARCTURUS_ENGINE_CACHE");
    rmdir(base);
}

// the A730's kernel reads the device buffers it does not write as textures, and says so to the dispatch; what it writes too
// it reads as a buffer, and another chip's kernel reads all of them so
TEST(a_kernel_reads_the_buffers_it_does_not_write_through_the_texture_cache) {
    if (!hasCompiler()) return;
    std::string why;
    for (auto& [name, reads] : {std::pair<const char*, bool>{"buf_to_tex", true}, {"fill_id", false}}) {
        std::vector<uint8_t> bc = bitcodeOf(name);
        CHECK(!bc.empty());
        if (bc.empty()) continue;
        auto k = compileAir(bc.data(), bc.size(), &why, {}, 0x07030001);
        CHECK(k != nullptr);
        if (k == nullptr) {
            std::printf("       %s\n", why.c_str());
            continue;
        }
        CHECK_EQ(k->kernel.bindlessTex, reads);
        CHECK_EQ(k->listing.find("isam.v.base0") != std::string::npos, reads);
        if (reads) CHECK(k->listing.find("ldib") == std::string::npos);
    }
    std::vector<uint8_t> bc = bitcodeOf("two_rounds");   // (reads IN, reads and writes OUT)
    CHECK(!bc.empty());
    if (bc.empty()) return;
    for (uint32_t chip : {kChipA730.id, kChipA635.id}) {
        auto k = compileAir(bc.data(), bc.size(), &why, {}, chip);
        CHECK(k != nullptr);
        if (k == nullptr) return;
        const bool a730 = chip == kChipA730.id;
        CHECK_EQ(k->kernel.bindlessTex, a730);
        CHECK_EQ(k->listing.find("isam.v.base0") != std::string::npos, a730);
        size_t ldibs = 0;
        for (size_t at = 0; (at = k->listing.find("ldib", at)) != std::string::npos; at++) ldibs++;
        if (a730) CHECK_EQ(ldibs, 1u);
        else CHECK(ldibs > 1);
    }
}

// a loop of two rounds that ends by a truth is unrolled, so that the array it fills is values in registers and not private
// memory (compiler.cpp: countTwoRoundLoops)
TEST(an_array_filled_by_a_loop_of_two_rounds_is_not_private_memory) {
    if (!hasCompiler()) return;
    std::string why;
    std::vector<uint8_t> bc = bitcodeOf("two_rounds");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    for (uint32_t chip : {kChipA730.id, kChipA635.id}) {
        auto k = compileAir(bc.data(), bc.size(), &why, {}, chip);
        CHECK(k != nullptr);
        if (k == nullptr) return;
        CHECK_EQ(k->kernel.pvtmemSize, 0u);
        CHECK(k->listing.find("ldp") == std::string::npos && k->listing.find("stp") == std::string::npos);
        CHECK(k->listing.find("br") == std::string::npos);   // (no loop is left)
    }
}

// a pixel, four bytes at a place aligned to four, is read and written as the one dword it is (compiler.cpp: wholeDwords); three
// bytes are not a dword, and are written by atomics
TEST(a_pixel_in_a_buffer_is_one_load_and_one_store) {
    if (!hasCompiler()) return;
    std::string why;
    std::vector<uint8_t> bc = bitcodeOf("pixel_swap");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    auto count = [](const std::string& s, const char* what) {
        size_t n = 0;
        for (size_t at = 0; (at = s.find(what, at)) != std::string::npos; at++) n++;
        return n;
    };
    for (uint32_t chip : {kChipA730.id, kChipA635.id}) {
        auto k = compileAir(bc.data(), bc.size(), &why, {}, chip);
        CHECK(k != nullptr);
        if (k == nullptr) return;
        CHECK_EQ(count(k->listing, "stib"), 2u);     // (a uchar4; a half3's first two)
        CHECK_EQ(count(k->listing, "atomic"), 2u);   // (a half3's third)
        CHECK_EQ(count(k->listing, "ldib") + count(k->listing, "isam."), 1u);
    }
}

// the same for an array that a loop of known rounds reads, however large the loop (compiler.cpp: unrollForLocals); one read
// at a place no loop counts stays in private memory
TEST(an_array_read_by_a_large_loop_of_known_rounds_is_not_private_memory) {
    if (!hasCompiler()) return;
    std::string why;
    for (auto& [name, bytes] : {std::pair<const char*, uint32_t>{"totals_out", 0}, {"pvt_fill", 512}}) {
        std::vector<uint8_t> bc = bitcodeOf(name);
        CHECK(!bc.empty());
        if (bc.empty()) return;
        for (uint32_t chip : {kChipA730.id, kChipA635.id}) {
            auto k = compileAir(bc.data(), bc.size(), &why, {}, chip);
            CHECK(k != nullptr);
            if (k == nullptr) return;
            CHECK_EQ(k->kernel.pvtmemSize, bytes);
            CHECK_EQ(k->listing.find("ldp") == std::string::npos, bytes == 0);
        }
    }
}

// what a kernel does with its threadgroup's number, size and its place in it, axis by axis: the place in the grid made of
// them leaves an axis free, anything else does not (place_by_hand: x and y so, z by its place alone)
TEST(a_kernel_that_makes_its_place_in_the_grid_by_hand_has_free_axes) {
    if (!hasCompiler()) return;
    for (auto& [name, axes] : {std::pair<const char*, uint32_t>{"place_by_hand", 3}, {"fill_id", 7}, {"width_id", 0}, {"tg_arg", 0}, {"edge_id", 4}}) {
        std::vector<uint8_t> bc = bitcodeOf(name);
        CHECK(!bc.empty());
        if (bc.empty()) continue;
        std::string why;
        auto k = compileAir(bc.data(), bc.size(), &why, {}, 0x07030001);
        CHECK(k != nullptr);
        if (k == nullptr) {
            std::printf("       %s: %s\n", name, why.c_str());
            continue;
        }
        CHECK_EQ(k->freeAxes, axes);
    }
}

// a grid of threads its threadgroups do not divide, through the C interface: run in pieces for a kernel that can tell, cut anew
// for one that cannot; a threadgroup no kernel can have is refused by name
TEST(threads_dispatched_in_threadgroups_that_do_not_divide_them) {
    if (!hasCompiler()) return;
    arcturus_engine_device* d = arcturus_engine_open_fake();
    arcturus_engine_queue* q = arcturus_engine_queue_new(d);
    arcturus_engine_buffer* out = arcturus_engine_buffer_new(d, 13 * 21 * 32);
    arcturus_engine_buffer* some = arcturus_engine_buffer_new(d, 64);
    arcturus_engine_buffer* bound[2] = {out, some};
    for (const char* name : {"edge_id", "fill_id"}) {
        std::vector<uint8_t> bc = bitcodeOf(name);
        CHECK(!bc.empty());
        if (bc.empty()) continue;
        arcturus_engine_kernel* k = arcturus_engine_kernel_compile_bitcode(bc.data(), bc.size());
        CHECK(k != nullptr);
        if (k == nullptr) continue;
        const unsigned grid[3] = {13, 21, 1}, size[3] = {8, 8, 1}, none[3] = {0, 21, 1}, large[3] = {64, 64, 1}, nothing[3] = {8, 0, 1};
        arcturus_engine_cb* cb = arcturus_engine_cb_new(q);
        CHECK_EQ(arcturus_engine_cb_dispatch_threads(cb, k, grid, size, bound, nullptr, 2, nullptr, 0, nullptr, 0), 0);
        CHECK_EQ(arcturus_engine_cb_dispatch_threads(cb, k, none, size, bound, nullptr, 2, nullptr, 0, nullptr, 0), 0);
        arcturus_engine_cb_commit(cb, nullptr, nullptr);
        arcturus_engine_cb_wait(cb);
        CHECK(arcturus_engine_cb_status(cb) == ARCTURUS_ENGINE_COMPLETED);
        CHECK(arcturus_engine_cb_error(cb)[0] == 0);
        arcturus_engine_cb_free(cb);
        for (const unsigned* bad : {large, nothing}) {
            cb = arcturus_engine_cb_new(q);
            CHECK_EQ(arcturus_engine_cb_dispatch_threads(cb, k, grid, bad, bound, nullptr, 2, nullptr, 0, nullptr, 0), bad == large && name[0] == 'f' ? 0 : -1);
            arcturus_engine_cb_free(cb);
        }
        arcturus_engine_kernel_free(k);
    }
    arcturus_engine_buffer_free(some);
    arcturus_engine_buffer_free(out);
    arcturus_engine_queue_free(q);
    arcturus_engine_close(d);
}

// a small local array of half vectors, summed into and written from by a loop's index, is kept in registers: no private memory
TEST(a_local_array_of_half_vectors_is_kept_in_registers) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("half_array");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {}, 0x07030001);
    CHECK(k != nullptr);
    if (k == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    CHECK_EQ(k->kernel.pvtmemSize, 0u);
    CHECK(k->listing.find("stp.") == std::string::npos);
    CHECK(k->listing.find("ldp.") == std::string::npos);
}

// small local arrays that come to more than registers hold of one array are arrays of their own, and none is private memory
TEST(many_small_local_arrays_are_kept_in_registers) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("many_arrays");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    for (const bool kept : {false, true}) {
        std::string why;
        if (kept) setenv("ARCTURUS_ENGINE_KEEP_SCRATCH", "1", 1);
        auto k = compileAir(bc.data(), bc.size(), &why, {}, 0x07030001);
        unsetenv("ARCTURUS_ENGINE_KEEP_SCRATCH");
        CHECK(k != nullptr);
        if (k == nullptr) {
            std::printf("       %s\n", why.c_str());
            return;
        }
        CHECK_EQ(k->kernel.pvtmemSize != 0, kept);
        CHECK_EQ(k->listing.find("ldp.") != std::string::npos, kept);
    }
}

// a kernel with a barrier that its registers for 1024 threads a threadgroup do not hold has a second one for 256 and fewer, which
// spills nothing; the dispatch takes the one for its threadgroup; and both come back out of the cache
TEST(a_crowded_kernel_has_another_for_small_threadgroups) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("crowded"), plain = bitcodeOf("many_arrays");
    CHECK(!bc.empty());
    if (bc.empty() || plain.empty()) return;
    std::string why;
    char dir[] = "/tmp/arcturus-few-XXXXXX";
    CHECK(mkdtemp(dir) != nullptr);
    const char* before = getenv("ARCTURUS_ENGINE_CACHE");
    const std::string kept = before != nullptr ? before : "";
    setenv("ARCTURUS_ENGINE_CACHE", (std::string(dir) + "/").c_str(), 1);
    for (int again = 0; again < 2; again++) {
        auto k = compileAir(bc.data(), bc.size(), &why, {}, 0x07030001);
        CHECK(k != nullptr);
        if (k == nullptr) {
            std::printf("       %s\n", why.c_str());
            break;
        }
        CHECK(k->kernel.pvtmemSize != 0);
        CHECK(k->few != nullptr);
        if (k->few == nullptr) break;
        CHECK_EQ(k->few->kernel.pvtmemSize, 0u);
        CHECK(k->few->kernel.maxReg > k->kernel.maxReg);
        CHECK(k->few->few == nullptr);
        CHECK_EQ(k->few->resources.size(), k->resources.size());
        CHECK(k->few->kernel.words == k->few->words.data());
        const uint32_t small[3] = {16, 16, 1}, large[3] = {16, 17, 1};
        CHECK(&forThreadgroup(*k, small) == k->few.get());
        CHECK(&forThreadgroup(*k, large) == k.get());
    }
    if (before != nullptr) setenv("ARCTURUS_ENGINE_CACHE", kept.c_str(), 1);
    else unsetenv("ARCTURUS_ENGINE_CACHE");
    (void)!system((std::string("rm -rf ") + dir).c_str());
    auto k = compileAir(plain.data(), plain.size(), &why, {}, 0x07030001);   // (no barrier: one is enough)
    CHECK(k != nullptr && k->few == nullptr);
}

// the hardware looks a texture instruction's alias up by its number alone: a full and a half one of the same instruction, the level and
// the slot past 15 here, may not have the same (a query of slot 22 answered for slot 0, tools/mesa/ir3-alias-numbers.patch)
TEST(aliases_of_one_instruction_have_numbers_of_their_own) {
    if (!hasCompiler()) return;
    std::vector<uint8_t> bc = bitcodeOf("tex_high");
    CHECK(!bc.empty());
    if (bc.empty()) return;
    std::string why;
    auto k = compileAir(bc.data(), bc.size(), &why, {}, 0x07030001);
    CHECK(k != nullptr);
    if (k == nullptr) {
        std::printf("       %s\n", why.c_str());
        return;
    }
    uint32_t both = 0;   // the instructions with an alias of either kind
    std::vector<std::string> full, half;
    std::istringstream lines(k->listing);
    for (std::string line; std::getline(lines, line);) {
        const size_t at = line.find("alias.tex.b");
        if (at != std::string::npos) {
            const size_t from = line.find(' ', at) + 1, to = line.find(',', from);
            const std::string reg = line.substr(from, to - from);
            (reg[0] == 'h' ? half : full).push_back(reg[0] == 'h' ? reg.substr(1) : reg);
            continue;
        }
        both += !full.empty() && !half.empty();
        for (const std::string& f : full) CHECK(std::find(half.begin(), half.end(), f) == half.end());
        full.clear(), half.clear();
    }
    CHECK(both >= 2);
    if (both < 2) std::printf("%s\n", k->listing.c_str());
}
