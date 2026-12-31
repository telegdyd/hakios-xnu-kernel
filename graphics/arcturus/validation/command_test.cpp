// The Metal model against the fake GPU, which runs the packets: what a blit leaves in memory, the order of
// completion, the states, and the refusals.
#include <atomic>
#include <cerrno>
#include <cstring>
#include <random>
#include <thread>

#include "arcturus-engine/command.hpp"
#include "arcturus-engine/fake_gpu.hpp"
#include "test.hpp"

using namespace arcturus::engine;

namespace {
struct Rig {
    explicit Rig(bool async = false, uint32_t delayUs = 0, bool recovers = true) {
        auto f = std::make_unique<FakeGpu>(async, delayUs, recovers);
        fake = f.get();
        gpu = std::make_unique<Gpu>(std::move(f));
        std::string why;
        queue = CommandQueue::make(*gpu, &why);
    }
    ~Rig() {
        queue.reset();
    }
    FakeGpu* fake;
    std::unique_ptr<Gpu> gpu;
    std::shared_ptr<CommandQueue> queue;
};

std::shared_ptr<Buffer> buffer(Rig& r, uint64_t n) {
    std::string why;
    auto b = newBuffer(*r.gpu, n, &why);
    CHECK(b != nullptr);
    return b;
}
}  // namespace

TEST(gpu_params) {
    // what the kernel answers (hakios: bsd/dev/hakios.adreno.c, hakios_gpu_parameter), written here from that source by
    // hand, so that the fake and this test are two readings of it and not one
    Rig r;
    uint64_t v = 0;
    CHECK_EQ(r.gpu->param(kParamGpuId, &v), 0);
    CHECK_EQ(v, 0ull);                                      // "GPU_ID: none, the chip ID says it"
    CHECK_EQ(r.gpu->param(kParamChipId, &v), 0);
    CHECK_EQ(uint32_t(v), 0x06030500u);                     // GPU_CHIP_ID (dt qcom,chipid) ...
    CHECK_EQ(v >> 32, FakeGpu::kSpeedBin);                  // ... "with the speed bin above it"
    CHECK_EQ(r.gpu->chipId(), 0x06030500u);
    CHECK_EQ(r.gpu->param(kParamGmemSize, &v), 0);
    CHECK_EQ(v, 512ull * 1024);
    CHECK_EQ(r.gpu->param(kParamMaxFreq, &v), 0);
    CHECK_EQ(v, 550000000ull);                              // core_khz * 1000, the default clock
    CHECK_EQ(r.gpu->param(kParamFaults, &v), 0);
    CHECK_EQ(v, 0ull);
    CHECK_EQ(r.gpu->param(kParamPriorities, &v), 0);
    CHECK_EQ(v, 1ull);
    CHECK_EQ(r.gpu->param(kParamHighestBankBit, &v), 0);
    CHECK_EQ(v, 14ull);
    CHECK_EQ(r.gpu->param(kParamUbwcSwizzle, &v), 0);
    CHECK_EQ(v, 6ull);
    CHECK_EQ(r.gpu->param(kParamMacrotileMode, &v), 0);
    CHECK_EQ(v, 1ull);
    CHECK_EQ(r.gpu->param(0x0e, &v), EINVAL);               // VA_START: "addresses are ours to give"
    CHECK_EQ(r.gpu->param(0x0f, &v), EINVAL);               // VA_SIZE
    CHECK_EQ(r.gpu->param(0x99, &v), EINVAL);
}

TEST(copy_moves_the_bytes) {
    Rig r;
    auto a = buffer(r, 1 << 20), b = buffer(r, 1 << 20);
    std::mt19937 rng(7);
    auto* pa = static_cast<uint32_t*>(a->contents());
    for (size_t i = 0; i < (1 << 18); i++) pa[i] = rng();
    memset(b->contents(), 0, 1 << 20);
    auto cb = r.queue->commandBuffer();
    CHECK(cb->copy(*a, 4096, *b, 8192, 500000));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    CHECK(memcmp(static_cast<uint8_t*>(b->contents()) + 8192, static_cast<uint8_t*>(a->contents()) + 4096, 500000) == 0);
    // nothing before or after the copied range was touched
    auto* pb = static_cast<uint8_t*>(b->contents());
    bool clean = true;
    for (size_t i = 0; i < 8192; i++) clean = clean && pb[i] == 0;
    for (size_t i = 8192 + 500000; i < (1 << 20); i++) clean = clean && pb[i] == 0;
    CHECK(clean);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

TEST(fill_any_length) {
    Rig r;
    auto b = buffer(r, 1 << 20);
    for (uint64_t len : {4ull, 64ull, 256ull, 260ull, 4096ull, 65540ull, 999996ull}) {
        memset(b->contents(), 0x11, 1 << 20);
        auto cb = r.queue->commandBuffer();
        CHECK(cb->fill(*b, 16, len, 0xa5));
        cb->commit();
        cb->waitUntilCompleted();
        auto* p = static_cast<uint8_t*>(b->contents());
        bool ok = p[15] == 0x11 && p[16 + len] == 0x11;
        for (uint64_t i = 16; i < 16 + len; i++) ok = ok && p[i] == 0xa5;
        CHECK(ok);
    }
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// A command buffer of more words than one CP_INDIRECT_BUFFER counts (IB_SIZE: 20 bits, 0xfffff words): 180 000 fills
// of a word each, six words of stream apiece, some 1.08 million words. Handed over as one IB, the command processor ran
// its size modulo 2^20 (the fake faults such an IB, as the GPU would cut it); as IBs cut between packets every fill
// lands. The control: the words before the first fill's and after the last one's are left as they were.
TEST(a_command_buffer_longer_than_one_indirect_buffer_runs_whole) {
    Rig r;
    constexpr uint32_t kFills = 180000;
    auto b = buffer(r, 4ull * (kFills + 2));
    memset(b->contents(), 0x11, 4ull * (kFills + 2));
    auto cb = r.queue->commandBuffer();
    bool recorded = true;
    for (uint32_t i = 0; i < kFills; i++) recorded = cb->fill(*b, 4ull * (i + 1), 4, uint8_t(i % 251 + 1)) && recorded;
    CHECK(recorded);
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
    const auto* p = static_cast<const uint8_t*>(b->contents());
    uint32_t wrong = 0;
    for (uint32_t i = 0; i < kFills; i++) wrong += p[4ull * (i + 1)] != uint8_t(i % 251 + 1) || p[4ull * (i + 1) + 3] != uint8_t(i % 251 + 1);
    CHECK_EQ(wrong, 0u);
    CHECK(p[0] == 0x11 && p[3] == 0x11 && p[4ull * (kFills + 1)] == 0x11);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

TEST(a_callers_own_memory_is_read_and_written_in_place) {
    alignas(0x4000) static uint8_t mine[0x4000];      // (one page of a program's; the buffer is its first three quarters)
    const size_t kMine = 3 * 4096;
    Rig r;
    std::string why;
    std::atomic<int> gone{0};
    CHECK(hostBuffer(*r.gpu, mine + 16, 4096, [&] { gone++; }, &why) == nullptr);   // not from a multiple of 4096
    CHECK(hostBuffer(*r.gpu, mine, 4000, [&] { gone++; }, &why) == nullptr);        // not a multiple of 4096
    CHECK_EQ(gone.load(), 0);
    auto h = hostBuffer(*r.gpu, mine, kMine, [&] { gone++; }, &why);
    auto b = buffer(r, kMine);
    CHECK(h != nullptr);
    CHECK(h->contents() == mine);
    // what the caller writes after the buffer was made is what the GPU reads...
    for (size_t i = 0; i < kMine; i++) mine[i] = uint8_t(i * 7);
    auto cb = r.queue->commandBuffer();
    CHECK(cb->copy(*h, 0, *b, 4096, 4096));
    CHECK(cb->fill(*h, 8192, 4096, 0x5a));
    cb->keep(h);
    h.reset();
    CHECK_EQ(gone.load(), 0);                                                     // (the GPU has it still)
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(memcmp(static_cast<uint8_t*>(b->contents()) + 4096, mine, 4096) == 0);
    // ...and what the GPU writes is in the caller's memory
    bool filled = true;
    for (size_t i = 8192; i < kMine; i++) filled = filled && mine[i] == 0x5a;
    CHECK(filled && mine[8191] == uint8_t(8191 * 7));
    cb.reset();
    CHECK_EQ(gone.load(), 1);
}

// Espresso's buffers: 4096 bytes and their multiples, from anywhere in a 16 KB page. Only those bytes are the buffer's, and
// what lies beside them in the page is left alone.
TEST(host_memory_inside_a_page_is_shared) {
    alignas(0x4000) static uint8_t page[2 * 0x4000];
    Rig r;
    std::string why;
    for (auto [at, length] : {std::pair<size_t, size_t>{0, 4096}, {3 * 4096, 4096}, {2 * 4096, 4 * 4096}}) {
        memset(page, 0x11, sizeof(page));
        auto h = hostBuffer(*r.gpu, page + at, length, nullptr, &why);
        CHECK(h != nullptr);
        CHECK(h->contents() == page + at);
        CHECK_EQ(h->length(), uint64_t(length));
        CHECK_EQ(h->gpuAddress() % 0x4000, uint64_t(at));
        auto b = buffer(r, length);
        memset(page + at, 0x22, length);
        auto cb = r.queue->commandBuffer();
        CHECK(cb->copy(*h, 0, *b, 0, length));
        CHECK(cb->fill(*h, 0, length, 0x5a));
        cb->commit();
        cb->waitUntilCompleted();
        bool read = true, written = true, beside = true;
        for (size_t i = 0; i < length; i++) read = read && static_cast<uint8_t*>(b->contents())[i] == 0x22;
        for (size_t i = 0; i < sizeof(page); i++) {
            if (i >= at && i < at + length) written = written && page[i] == 0x5a;
            else beside = beside && page[i] == 0x11;
        }
        CHECK(read);
        CHECK(written);
        CHECK(beside);
    }
}

TEST(copy_then_fill_in_one_buffer_keeps_order) {
    Rig r;
    auto a = buffer(r, 4096), b = buffer(r, 4096);
    memset(a->contents(), 0x5a, 4096);
    auto cb = r.queue->commandBuffer();
    CHECK(cb->fill(*b, 0, 4096, 0x00));
    CHECK(cb->copy(*a, 0, *b, 1024, 1024));
    CHECK(cb->fill(*b, 1536, 256, 0xff));
    cb->commit();
    cb->waitUntilCompleted();
    auto* p = static_cast<uint8_t*>(b->contents());
    CHECK_EQ(p[1023], 0x00);
    CHECK_EQ(p[1024], 0x5a);
    CHECK_EQ(p[1535], 0x5a);
    CHECK_EQ(p[1536], 0xff);
    CHECK_EQ(p[1791], 0xff);
    CHECK_EQ(p[1792], 0x5a);
    CHECK_EQ(p[2048], 0x00);
}

// a placement heap's resources: ranges of one memory, which may overlap
TEST(parts_of_a_buffer_share_its_memory_and_its_order) {
    Rig r;
    std::string why;
    auto whole = buffer(r, 1 << 16), from = buffer(r, 4096), to = buffer(r, 4096);
    memset(whole->contents(), 0x11, 1 << 16);
    memset(from->contents(), 0x5a, 4096);
    auto a = partOf(whole, 0x1100, 4096, &why), b = partOf(whole, 0x1900, 4096, &why);
    CHECK(a != nullptr && b != nullptr);
    CHECK_EQ(a->gpuAddress(), whole->gpuAddress() + 0x1100);
    CHECK(a->contents() == static_cast<uint8_t*>(whole->contents()) + 0x1100);
    CHECK_EQ(a->length(), 4096u);
    CHECK_EQ(a->mapped(), whole->mapped() - 0x1100);
    CHECK(&a->bo() == &whole->bo());
    // a part of a part, and an address inside one found as the whole buffer's
    auto inner = partOf(b, 0x100, 16, &why);
    CHECK_EQ(inner->gpuAddress(), whole->gpuAddress() + 0x1a00);
    uint64_t offset = 0;
    CHECK(bufferAt(inner->gpuAddress() + 4, &offset) == whole);
    CHECK_EQ(offset, 0x1a04u);
    // A written, then read through B where the two overlap, then B written over it: in that order on the GPU
    auto cb = r.queue->commandBuffer();
    CHECK(cb->copy(*from, 0, *a, 0, 4096));
    CHECK(cb->copy(*b, 0, *to, 0, 4096));
    CHECK(cb->fill(*b, 0, 4096, 0xee));
    // (the parts go before the GPU is done, and the whole buffer with them: the command buffer has what it needs)
    cb->keep(a);
    cb->keep(b);
    a.reset();
    b.reset();
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    auto* t = static_cast<uint8_t*>(to->contents());
    CHECK_EQ(t[0], 0x5a);
    CHECK_EQ(t[0x7ff], 0x5a);
    CHECK_EQ(t[0x800], 0x11);
    auto* w = static_cast<uint8_t*>(whole->contents());
    CHECK_EQ(w[0x10ff], 0x11);
    CHECK_EQ(w[0x1100], 0x5a);
    CHECK_EQ(w[0x18ff], 0x5a);
    CHECK_EQ(w[0x1900], 0xee);
    CHECK_EQ(w[0x28ff], 0xee);
    CHECK_EQ(w[0x2900], 0x11);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

TEST(a_part_keeps_the_memory_and_lies_inside_it) {
    Rig r;
    std::string why;
    auto whole = buffer(r, 1 << 16);
    const uint64_t before = r.gpu->allocatedBytes();
    auto part = partOf(whole, 4096, 4096, &why);
    CHECK_EQ(r.gpu->allocatedBytes(), before);   // (no memory of its own)
    CHECK(partOf(whole, 1 << 16, 1, &why) == nullptr);
    CHECK(partOf(whole, 1, 1 << 16, &why) == nullptr);
    CHECK(partOf(whole, ~uint64_t(0), 2, &why) == nullptr);
    CHECK(partOf(whole, 0, 0, &why) == nullptr);
    CHECK(why.find("do not lie in a buffer of 65536 bytes") != std::string::npos);
    whole.reset();
    memset(part->contents(), 0x77, 4096);
    CHECK_EQ(r.gpu->allocatedBytes(), before);
    part.reset();
    CHECK(r.gpu->allocatedBytes() < before);
}

TEST(unaligned_copies_go_through_the_2d_engine_byte_for_byte) {
    Rig r;
    auto a = buffer(r, 65536), b = buffer(r, 65536);
    auto* pa = static_cast<uint8_t*>(a->contents());
    auto* pb = static_cast<uint8_t*>(b->contents());
    // every byte of the source its own (a period of 251, prime, so no shift of a few bytes lands on the same values)
    for (uint32_t i = 0; i < 65536; i++) pa[i] = uint8_t(i % 251 + 1);
    memset(pb, 0xee, 65536);
    auto cb = r.queue->commandBuffer();
    CHECK(cb->copy(*a, 1, *b, 70, 37));          // across a 64-byte line, source and destination at different offsets in it
    CHECK(cb->copy(*a, 3, *b, 1029, 20000));     // longer than one row of the engine (0x4000 texels)
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    CHECK_EQ(r.fake->stats().faults, 0u);
    CHECK(memcmp(pb + 70, pa + 1, 37) == 0);
    CHECK(memcmp(pb + 1029, pa + 3, 20000) == 0);
    // the bytes on either side of each range are what they were
    CHECK_EQ(pb[69], 0xee);
    CHECK_EQ(pb[107], 0xee);
    CHECK_EQ(pb[1028], 0xee);
    CHECK_EQ(pb[21029], 0xee);
}

TEST(copies_outside_a_buffer_and_unaligned_fills_are_refused) {
    Rig r;
    auto a = buffer(r, 4096), b = buffer(r, 4096);
    auto cb = r.queue->commandBuffer();
    CHECK(!cb->copy(*a, 0, *b, 4000, 200));  // past the end
    std::atomic<int> handled{0};
    cb->addCompletedHandler([&](CommandBuffer& c) { handled += c.status() == CommandBuffer::kError ? 1 : 100; });
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kError);
    CHECK(!cb->error().empty());
    CHECK_EQ(handled.load(), 1);
    CHECK_EQ(r.fake->stats().submits, 0u);    // nothing of it reached the GPU
    auto cb2 = r.queue->commandBuffer();
    CHECK(!cb2->fill(*b, 2, 4, 0));
}

TEST(handlers_run_in_commit_order_while_the_gpu_is_behind) {
    Rig r(true, 200);
    auto b = buffer(r, 65536);
    std::vector<int> order;
    std::mutex m;
    std::vector<std::shared_ptr<CommandBuffer>> all;
    r.fake->pause();
    for (int i = 0; i < 40; i++) {
        auto cb = r.queue->commandBuffer();
        cb->fill(*b, 4 * i, 4, uint8_t(i));
        cb->addCompletedHandler([&, i](CommandBuffer&) {
            std::lock_guard<std::mutex> g(m);
            order.push_back(i);
        });
        cb->commit();
        CHECK(cb->status() == CommandBuffer::kScheduled);   // committed and handed over, the GPU not done
        all.push_back(cb);
    }
    r.fake->resume();
    all.back()->waitUntilCompleted();
    // the last one done means every one before it is done, with its handler run
    for (auto& cb : all) cb->waitUntilCompleted();
    CHECK_EQ(order.size(), size_t(40));
    bool inOrder = true;
    for (int i = 0; i < int(order.size()); i++) inOrder = inOrder && order[i] == i;
    CHECK(inOrder);
    auto* p = static_cast<uint8_t*>(b->contents());
    CHECK_EQ(p[4 * 39], 39);
}

// Whether the GPU still has a buffer to use (Metal's -isComplete and -waitUntilComplete of a resource): from the commit
// that uses it until the GPU is past it, whoever waits and whether or not the command buffer's handlers have run
TEST(memory_is_busy_from_the_commit_that_uses_it_until_the_gpu_is_past_it) {
    Rig r(true, 200);
    auto used = buffer(r, 4096), other = buffer(r, 4096);
    CHECK(!used->bo().busy());
    r.fake->pause();
    auto cb = r.queue->commandBuffer();
    cb->fill(*used, 0, 4096, 7);
    CHECK(!used->bo().busy());      // recorded, not committed
    cb->commit();
    CHECK(used->bo().busy());
    CHECK(!other->bo().busy());
    used->bo().waitIdle(1000000);   // (out of patience: the GPU is held)
    CHECK(used->bo().busy());
    std::thread later([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        r.fake->resume();
    });
    used->bo().waitIdle(5000000000);
    CHECK(!used->bo().busy());
    CHECK_EQ(static_cast<uint8_t*>(used->contents())[4095], 7);
    later.join();
    cb->waitUntilCompleted();

    // a commit put off is one all the same, though the GPU has not seen it, and a waiter on another thread wakes for it
    auto held = r.queue->commandBuffer();
    held->fill(*used, 0, 4096, 9);
    held->held();
    CHECK(used->bo().busy());
    std::thread commits([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        held->commit();
    });
    used->bo().waitIdle(5000000000);
    CHECK(!used->bo().busy());
    CHECK_EQ(static_cast<uint8_t*>(used->contents())[0], 9);
    commits.join();
    held->waitUntilCompleted();

    // one that fails lets go of what it had
    auto bad = r.queue->commandBuffer();
    bad->fill(*other, 0, 4096, 1);
    bad->held();
    bad->refuse("on purpose");
    bad->commit();
    bad->waitUntilCompleted();
    CHECK(!other->bo().busy());
}

TEST(command_memory_is_used_again) {
    Rig r(true);
    auto b = buffer(r, 4096);
    for (int i = 0; i < 100; i++) {
        auto cb = r.queue->commandBuffer();
        cb->fill(*b, 0, 4096, uint8_t(i));
        cb->commit();
        cb->waitUntilCompleted();
    }
    // one command stream's buffer, taken back after every completion: not a hundred of them
    CHECK(r.queue->idleCommandBuffers() <= 2);
    CHECK(r.fake->liveBuffers() <= 4);
}

TEST(what_is_only_kept_goes_when_there_is_no_memory) {
    // The cache's buffers and what the engine's owner says it can do without make room for one that does not fit; the
    // phone's program had 4 GB of address space, all of it buffers nobody used any more, and was refused for ever.
    Rig r;
    std::shared_ptr<Buffer> held = buffer(r, 4 << 20);
    uint32_t asked = 0;
    r.gpu->onLowMemory([&] {
        asked++;
        held.reset();
    });
    { auto a = buffer(r, 1 << 20); }
    CHECK_EQ(r.gpu->cachedBytes(), uint64_t(1) << 20);
    const uint32_t live = r.fake->liveBuffers();
    r.fake->setRoom(10 << 20);
    auto fits = buffer(r, 4 << 20);
    CHECK_EQ(asked, 0u);
    auto b = buffer(r, 5 << 20);
    CHECK_EQ(asked, 1u);
    CHECK_EQ(r.gpu->cachedBytes(), 0u);
    CHECK_EQ(r.fake->liveBuffers(), live);   // (two more, and two gone)
    // the twin: with nothing left to let go of it is refused, once, and leaves nothing behind
    std::string why;
    CHECK(newBuffer(*r.gpu, 5 << 20, &why) == nullptr);
    CHECK_EQ(asked, 2u);
    CHECK_EQ(r.fake->liveBuffers(), live);
}

TEST(buffers_are_given_back) {
    // let go of, a buffer is kept by the Gpu for the next one of its size (Gpu::cache_), open in the kernel and no longer
    // counted as allocated; one larger than the cache keeps any of is closed at once
    Rig r;
    const uint32_t before = r.fake->liveBuffers();
    {
        auto a = buffer(r, 1 << 16);
        auto b = buffer(r, 1 << 16);
        CHECK_EQ(r.fake->liveBuffers(), before + 2);
    }
    CHECK_EQ(r.gpu->cachedBytes(), uint64_t(2) << 16);
    CHECK_EQ(r.gpu->allocatedBytes(), 0u);
    CHECK_EQ(r.fake->liveBuffers(), before + 2);
    {
        auto big = buffer(r, 32ull << 20);
        CHECK_EQ(r.fake->liveBuffers(), before + 3);
    }
    CHECK_EQ(r.fake->liveBuffers(), before + 2);
    CHECK_EQ(r.gpu->cachedBytes(), uint64_t(2) << 16);
}

TEST(a_buffer_let_go_of_is_given_again_zeroed_and_a_texture_as_it_was) {
    Rig r;
    std::string why;
    uint64_t address = 0;
    {
        auto t = newBuffer(*r.gpu, 1 << 16, &why);
        CHECK(t != nullptr);
        memset(t->contents(), 0xab, 1 << 16);
        address = t->gpuAddress();
    }
    const uint32_t live = r.fake->liveBuffers();
    {
        // the same memory, nothing new from the kernel; a texture's (newBuffer) as its last owner left it
        auto t = newBuffer(*r.gpu, 1 << 16, &why);
        CHECK(t != nullptr);
        CHECK_EQ(t->gpuAddress(), address);
        CHECK_EQ(r.fake->liveBuffers(), live);
        CHECK_EQ(static_cast<const uint8_t*>(t->contents())[100], 0xab);
        CHECK_EQ(r.gpu->cachedBytes(), 0u);
    }
    {
        // a buffer's (newZeroedBuffer) all 0 again, as Metal's new buffers are
        auto b = newZeroedBuffer(*r.gpu, 1 << 16, &why);
        CHECK(b != nullptr);
        CHECK_EQ(b->gpuAddress(), address);
        bool zero = true;
        for (uint32_t i = 0; i < (1u << 16); i++) zero = zero && static_cast<const uint8_t*>(b->contents())[i] == 0;
        CHECK(zero);
    }
    {
        // another size is new memory; the kept one stays kept
        auto c = newZeroedBuffer(*r.gpu, 1 << 17, &why);
        CHECK(c != nullptr);
        CHECK(c->gpuAddress() != address);
        CHECK_EQ(r.gpu->cachedBytes(), uint64_t(1) << 16);
    }
}

TEST(a_kept_buffer_up_to_a_quarter_larger_is_given_for_a_smaller_one) {
    Rig r;
    std::string why;
    uint64_t address = 0;
    {
        auto t = newBuffer(*r.gpu, 80 << 10, &why);   // (five of the driver's 16 KB pages)
        CHECK(t != nullptr);
        address = t->gpuAddress();
    }
    {
        // 48 KB: 80 is more than a quarter larger, new memory
        auto small = newBuffer(*r.gpu, 48 << 10, &why);
        CHECK(small != nullptr);
        CHECK(small->gpuAddress() != address);
    }
    {
        // 64 KB: the 80 KB one, its length the one asked for
        auto t = newBuffer(*r.gpu, 64 << 10, &why);
        CHECK(t != nullptr);
        CHECK_EQ(t->gpuAddress(), address);
        CHECK_EQ(t->length(), uint64_t(64) << 10);
    }
}

TEST(a_bad_stream_is_a_hang_the_kernel_resets_the_gpu_for) {
    // a packet the real GPU hangs on, with the kernel's gpu_recover=1: the hung submission's own wait fails, FAULTS
    // counts the reset, and the GPU takes work again
    Rig r;
    int e = 0;
    auto bo = r.gpu->newBo(4096, 0, &e);
    auto* w = static_cast<uint32_t*>(bo->cpu());
    w[0] = pm4::type7(0x7f, 0) ^ (1u << 15);   // parity broken
    uint32_t fence = 0;
    CHECK_EQ(r.gpu->submit(0, *bo, 0, 1, {}, &fence), 0);
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), ETIMEDOUT);
    CHECK_EQ(r.fake->stats().faults, 1u);
    CHECK_EQ(r.gpu->faults(), 1ull);
    w[0] = pm4::type7(pm4::kNop, 0);
    CHECK_EQ(r.gpu->submit(0, *bo, 0, 1, {}, &fence), 0);
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
    CHECK_EQ(r.gpu->faults(), 1ull);
}

TEST(a_command_buffer_behind_a_hang_is_given_up_not_run) {
    // The reset gives up everything the GPU had been given: the fence word is set to the last submission's number, so
    // a command buffer behind the hung one completes without having run. It must say so, not claim completion over
    // memory it never touched (two zero buffers were once counted as a match that way).
    Rig r(true);
    auto b = buffer(r, 4096);
    memset(b->contents(), 0, 4096);
    r.fake->pause();
    int e = 0;
    auto bad = r.gpu->newBo(4096, 0, &e);
    static_cast<uint32_t*>(bad->cpu())[0] = pm4::type7(0x7f, 0) ^ (1u << 15);
    uint32_t fence = 0;
    CHECK_EQ(r.gpu->submit(0, *bad, 0, 1, {}, &fence), 0);   // first in the ring: hangs
    auto cb = r.queue->commandBuffer();                        // behind it
    CHECK(cb->fill(*b, 0, 4096, 0xee));
    cb->commit();
    r.fake->resume();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kError);
    CHECK(cb->error().find("given up") != std::string::npos);
    CHECK_EQ(static_cast<uint8_t*>(b->contents())[0], 0);     // and indeed nothing of it ran
    CHECK_EQ(r.gpu->faults(), 1ull);
    // committed after the reset: runs
    auto cb2 = r.queue->commandBuffer();
    CHECK(cb2->fill(*b, 0, 4096, 0xee));
    cb2->commit();
    cb2->waitUntilCompleted();
    CHECK(cb2->status() == CommandBuffer::kCompleted);
    CHECK_EQ(static_cast<uint8_t*>(b->contents())[4095], 0xee);
}

TEST(without_recovery_the_first_hang_ends_every_later_wait) {
    // the kernel without gpu_recover=1: gGPUReported is set by the first wait that times out and never cleared
    Rig r(false, 0, false);
    int e = 0;
    auto bo = r.gpu->newBo(4096, 0, &e);
    auto* w = static_cast<uint32_t*>(bo->cpu());
    w[0] = pm4::type7(0x7f, 0) ^ (1u << 15);
    uint32_t fence = 0;
    CHECK_EQ(r.gpu->submit(0, *bo, 0, 1, {}, &fence), 0);
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), ETIMEDOUT);
    CHECK_EQ(r.gpu->faults(), 0ull);                           // no reset to count
    w[0] = pm4::type7(pm4::kNop, 0);
    CHECK_EQ(r.gpu->submit(0, *bo, 0, 1, {}, &fence), 0);     // still taken, as the ring takes them ...
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), ETIMEDOUT);    // ... and never run
    auto b = buffer(r, 4096);
    auto cb = r.queue->commandBuffer();
    CHECK(cb->fill(*b, 0, 4096, 0x11));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kError);
    CHECK(cb->error().find("without gpu_recover=1") != std::string::npos);
}

TEST(a_hang_with_no_reset_quarantines_the_command_buffers_memory) {
    // Without gpu_recover=1 a wait times out with the GPU neither finishing the work nor reset: it may still be reading
    // the command buffer's command BO, slabs and stamps. They must not go back to a pool for the next buffer to overwrite
    // -- the queue holds the whole command buffer in quarantine instead.
    Rig r(false, 0, false);
    int e = 0;
    auto bo = r.gpu->newBo(4096, 0, &e);
    static_cast<uint32_t*>(bo->cpu())[0] = pm4::type7(0x7f, 0) ^ (1u << 15);   // a packet the GPU hangs on
    uint32_t fence = 0;
    CHECK_EQ(r.gpu->submit(0, *bo, 0, 1, {}, &fence), 0);
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), ETIMEDOUT);   // wedged, no reset
    CHECK_EQ(r.gpu->faults(), 0ull);
    CHECK_EQ(r.queue->quarantinedCount(), size_t(0));
    auto b = buffer(r, 4096);
    auto cb = r.queue->commandBuffer();
    CHECK(cb->fill(*b, 0, 4096, 0x11));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kError);
    CHECK_EQ(r.queue->quarantinedCount(), size_t(1));   // its memory held, not pooled
}

TEST(a_fence_never_handed_out_is_a_hang) {
    // the kernel does not know such a fence: it waits the whole patience, and that is a hang like any other
    Rig r;
    CHECK_EQ(r.gpu->wait(0, 7, 1000000), ETIMEDOUT);
    CHECK_EQ(r.gpu->faults(), 1ull);
}

TEST(big_copies_are_cut_into_packets_the_gpu_takes) {
    Rig r;
    auto a = buffer(r, 16 << 20), b = buffer(r, 16 << 20);
    auto* pa = static_cast<uint32_t*>(a->contents());
    for (size_t i = 0; i < (4u << 20); i++) pa[i] = uint32_t(i * 2654435761u);
    auto cb = r.queue->commandBuffer();
    CHECK(cb->copy(*a, 0, *b, 0, 16 << 20));
    CHECK(cb->fill(*a, 0, 16 << 20, 0x77));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    CHECK_EQ(static_cast<uint32_t*>(b->contents())[(4u << 20) - 1], uint32_t(((4u << 20) - 1) * 2654435761u));
    CHECK_EQ(static_cast<uint8_t*>(a->contents())[(16 << 20) - 1], 0x77);
    CHECK_EQ(r.fake->stats().faults, 0u);
}
