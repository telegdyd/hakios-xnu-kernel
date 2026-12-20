// arcturus-engine: what the compiler is, for the compiled-stage cache's key (src/compiler.cpp: stageCacheName).
//
// SPDX-License-Identifier: MIT
//
// The Makefile's hash (ARCTURUS_ENGINE_CACHE_BUILD) of the objects that make a stage -- compiler.o, link.o
// (render::link) and texture.o (makeSampler: the inline samplers' words) -- and of the Mesa archives linked in. The
// objects, not the sources: a stage is the code those objects run, so an edit of a header the compiler does not use
// (the encoder's, render.hpp's GMEM plan, gen7.hpp) or a comment leaves the key and the image's seeded stages as they
// were, while a change of Stage's or Sampler's layout, which the cache writes as it lies in memory, changes the
// compiler's code and so the key. Before, the key hashed compiler.cpp and every header: the A730 GMEM path's
// encoder headers emptied all 312 seeded stages. This file is its own object so that compiler.o does not hold the hash of itself.
// Without the define (the host tests, a build without Mesa), the old key: a build is its own.
#include "arcturus-engine/kernel.hpp"
#include "arcturus-engine/render.hpp"

namespace arcturus::engine {

namespace {
#ifdef ARCTURUS_ENGINE_CACHE_BUILD
constexpr char kBuild[] = ARCTURUS_ENGINE_CACHE_BUILD;
#else
constexpr char kBuild[] = __DATE__ " " __TIME__;
#endif

// This build's generation of the cache: a hash of kBuild and the layout of Stage, the first part of every file's name
// (src/compiler.cpp: stageCacheGeneration). Worked out here, as text after a mark, so that it can be read out of the built
// plug-in too: darwin/userland/root26-darwin.sh puts only a seed's files of this generation into the small image.
struct GenerationTag {
    char text[sizeof("arcturus-cache-generation:") + 8];
};
constexpr GenerationTag generationTag() {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i + 1 < sizeof(kBuild); i++) h = (h ^ uint8_t(kBuild[i])) * 16777619u;
    const uint32_t layout[2] = {uint32_t(sizeof(Stage)), uint32_t(sizeof(Kernel))};
    for (uint32_t v : layout) {
        for (int i = 0; i < 4; i++) h = (h ^ ((v >> (8 * i)) & 0xff)) * 16777619u;
    }
    h |= 1;
    GenerationTag t{};
    const char mark[] = "arcturus-cache-generation:";
    size_t at = 0;
    for (; at + 1 < sizeof(mark); at++) t.text[at] = mark[at];
    for (int i = 0; i < 8; i++) t.text[at++] = "0123456789abcdef"[(h >> (28 - 4 * i)) & 0xf];
    return t;
}
constexpr GenerationTag kTag = generationTag();
}  // namespace

extern const char* const kCacheBuild;
const char* const kCacheBuild = kBuild;
extern const char* const kCacheGeneration;   // the eight digits
const char* const kCacheGeneration = kTag.text + sizeof("arcturus-cache-generation:") - 1;

}  // namespace arcturus::engine
