#include "arcturus-engine/command.hpp"
#include "arcturus-engine/texture.hpp"
#include "arcturus-engine/chip.hpp"
#include "arcturus-engine/drawprof.hpp"
#include "arcturus-engine/gen7.hpp"

#include <thread>
#include <chrono>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <map>
#include <mutex>
#include <cstring>
#if defined(__APPLE__)
#include <pthread.h>
#endif

namespace arcturus::engine {

CommandBuffer::CommandBuffer(std::shared_ptr<CommandQueue> queue)
    : owner_(std::move(queue)), queue_(*owner_), stream_(queue_.gpu().chipId()), drawBody_(stream_.chipId()),
      drawBodySys_(stream_.chipId()), drawHead_(stream_.chipId()), drawHeadSys_(stream_.chipId()) {}

namespace {
constexpr size_t kCommandBo = 64 * 1024;           // one command buffer's packets, at most (grown when needed)
constexpr size_t kSpareStreams = 4;                 // command buffers' stream memory a queue keeps for the next ones
constexpr int64_t kPatienceNs = 5000000000;        // one wait for a fence
constexpr int kPatienceTurns = 12;                 // ... so many of them, a minute: then the buffer is an error (CommandQueue::waiter)
constexpr uint32_t kFillHead = 64;                 // words written by CP_MEM_WRITE before the copies double them
// The most one CP_MEMCPY moves. On the phone (27 October) 125 000 words in one packet took 4.2 ms, and 4 Mi words (16 MB)
// in one packet hung the GPU ("no answer" from the kernel's driver, and the system after it). Cut into packets of this
// size, each waited for before the next, the same copy is a row of small ones.
constexpr uint32_t kMemcpyMax = 64 * 1024;
}  // namespace

void appendStream(pm4::Stream& to, const pm4::Stream& from);   // render.cpp's: a pass of its own onto the buffer's stream

namespace {
std::mutex gAddressLock;
std::map<uint64_t, std::weak_ptr<Buffer>> gByAddress;   // by gpuAddress, every Buffer newBuffer made and still alive

std::shared_ptr<Buffer> addressed(Buffer* raw) {
    const uint64_t at = raw->gpuAddress();
    std::shared_ptr<Buffer> b(raw, [at](Buffer* x) {
        {
            std::lock_guard<std::mutex> g(gAddressLock);
            auto it = gByAddress.find(at);
            if (it != gByAddress.end() && it->second.expired()) gByAddress.erase(it);
        }
        delete x;
    });
    std::lock_guard<std::mutex> g(gAddressLock);
    gByAddress[at] = b;
    return b;
}
}  // namespace

std::shared_ptr<Buffer> bufferAt(uint64_t address, uint64_t* offset) {
    std::lock_guard<std::mutex> g(gAddressLock);
    auto it = gByAddress.upper_bound(address);
    if (it == gByAddress.begin()) return nullptr;
    --it;
    std::shared_ptr<Buffer> b = it->second.lock();
    if (b == nullptr || address - it->first >= b->length()) return nullptr;
    *offset = address - it->first;
    return b;
}

std::atomic<uint32_t> gBuffersMade{0}, gBuffersReused{0};
std::atomic<uint64_t> gBytesMade{0};

namespace {
std::shared_ptr<Buffer> madeBuffer(Gpu& gpu, uint64_t length, std::string* why, uint64_t minBacking, bool zeroed) {
    gBuffersMade++;
    gBytesMade += length;
    int error = 0;
    std::unique_ptr<Bo> bo = gpu.newBo(std::max(length, minBacking), kBoWriteCombined, &error, zeroed);
    if (bo == nullptr) {
        *why = "the driver gave no buffer of " + std::to_string(length) + " bytes: " + strerror(error);
        return nullptr;
    }
    return addressed(new Buffer(std::move(bo), length));
}
}  // namespace

std::shared_ptr<Buffer> newBuffer(Gpu& gpu, uint64_t length, std::string* why, uint64_t minBacking) {
    return madeBuffer(gpu, length, why, minBacking, false);
}

std::shared_ptr<Buffer> newZeroedBuffer(Gpu& gpu, uint64_t length, std::string* why, uint64_t minBacking) {
    return madeBuffer(gpu, length, why, minBacking, true);
}

std::shared_ptr<Buffer> partOf(std::shared_ptr<Buffer> of, uint64_t offset, uint64_t length, std::string* why) {
    if (of == nullptr || length == 0 || offset > of->length() || length > of->length() - offset) {
        *why = std::to_string(length) + " bytes at offset " + std::to_string(offset) + " do not lie in a buffer of " +
               std::to_string(of != nullptr ? of->length() : 0) + " bytes";
        return nullptr;
    }
    return std::make_shared<Buffer>(std::move(of), offset, length);
}

namespace {
// One slab is 32 draw tables. Pieces are cut at 256 bytes, which is more than anything in them wants (128 for a
// program's preload and the border colour, 64 for a texture descriptor), and a piece of a page or more starts on a
// page, so that a table lies in memory as it did in a buffer of its own.
constexpr uint64_t kSlabBytes = 256 * 1024;
constexpr uint64_t kPieceAlign = 256;
constexpr uint64_t kPageAlign = 4096;
}  // namespace

bool CommandBuffer::piece(uint64_t bytes, Piece* out, std::string* why) {
    bytes = (std::max<uint64_t>(bytes, 1) + kPieceAlign - 1) & ~(kPieceAlign - 1);
    const uint64_t align = bytes >= kPageAlign ? kPageAlign : kPieceAlign;
    const uint64_t alignedUsed = slab_ != nullptr ? (slabUsed_ + align - 1) & ~(align - 1) : 0;
    if (bytes > kSlabBytes / 4) {
        // (a piece this large in a slab would leave most of the slab unused when the next one did not fit)
        out->buffer = queue_.takeBuffer(bytes, why);
        out->offset = 0;
        if (out->buffer != nullptr) slabs_.push_back(out->buffer);
    } else {
        if (slab_ == nullptr || alignedUsed > kSlabBytes || kSlabBytes - alignedUsed < bytes) {
            drawprof::count(drawprof::kSlabsTaken);
            slab_ = queue_.takeSlab(kSlabBytes, why, false);
            slabUsed_ = 0;
            slabZeroed_ = false;
            if (slab_ != nullptr) slabs_.push_back(slab_);
        } else {
            slabUsed_ = alignedUsed;
        }
        out->buffer = slab_;
        out->offset = slabUsed_;
        if (slab_ != nullptr) {
            if (!slabZeroed_) std::memset(out->contents(), 0, bytes);
            slabUsed_ += bytes;
        }
    }
    if (out->buffer == nullptr) {
        return false;
    }
    if (out->offset == 0) {
        useOnce(*out->buffer, true);
        keepOnce(out->buffer);
    }
    return true;
}

bool CommandBuffer::drawAlloc(uint32_t bytes, uint32_t align, uint64_t* gpuAddr, uint8_t** cpuPtr, std::string* why) {
    if (bytes == 0) {
        *gpuAddr = 0;
        *cpuPtr = nullptr;
        return true;
    }
    const uint64_t a = std::max<uint64_t>(align, 64);
    uint64_t off = slab_ != nullptr ? (slabUsed_ + a - 1) & ~(a - 1) : 0;
    if (bytes > kSlabBytes / 4) {
        std::shared_ptr<Buffer> b = queue_.takeBuffer(bytes, why, false);
        if (b == nullptr) return false;
        slabs_.push_back(b);
        useOnce(*b, true);
        keepOnce(b);
        *gpuAddr = b->gpuAddress();
        *cpuPtr = static_cast<uint8_t*>(b->contents());
        return true;
    }
    if (slab_ == nullptr || off + bytes > kSlabBytes) {
        drawprof::count(drawprof::kSlabsTaken);
        std::shared_ptr<Buffer> b = queue_.takeSlab(kSlabBytes, why, false);
        if (b == nullptr) return false;
        slabs_.push_back(b);
        useOnce(*b, true);
        keepOnce(b);
        slab_ = std::move(b);
        slabUsed_ = 0;
        slabZeroed_ = false;
        off = 0;
    }
    *gpuAddr = slab_->gpuAddress() + off;
    *cpuPtr = static_cast<uint8_t*>(slab_->contents()) + off;
    slabUsed_ = off + bytes;
    return true;
}

uint64_t CommandBuffer::programAddress(const Kernel& k, ProgramMemo* memo, bool isFs, std::string* why) {
    if (uint64_t hit = uploaded_.find(k, memo, bindingsOnce()); hit != 0) {
        return hit;
    }
    if (memo != nullptr && bindingsOnce()) {
        std::shared_ptr<Buffer> b;
        std::shared_ptr<const std::vector<uint32_t>> keptWords;
        uint64_t gpuAddr = 0;
        {
            std::lock_guard<std::mutex> g(memo->lock);
            ProgramMemo::UploadCache& u = isFs ? memo->fsUpload : memo->vsUpload;
            if (u.domain == queue_.serial() && u.words == k.words && u.numWords == k.numWords && u.keptWords != nullptr) {
                b = u.buffer.lock();
                if (b != nullptr) {
                    keptWords = u.keptWords;
                    gpuAddr = u.gpuAddress;
                }
            }
        }
        if (b != nullptr && keptWords->size() == k.numWords) {
            bool same = true;
            for (uint32_t j = 0; j < k.numWords; j += 64) {
                if ((*keptWords)[j] != k.words[j]) { same = false; break; }
            }
            if (same && (k.numWords == 0 || keptWords->back() == k.words[k.numWords - 1])) {
                useOnce(*b, false);
                keepOnce(b);
                uploaded_.insert(k.words, std::move(keptWords), gpuAddr, memo);
                return gpuAddr;
            }
        }
    }
    drawprof::count(drawprof::kProgramMisses);
    std::shared_ptr<const std::vector<uint32_t>> words;
    std::shared_ptr<Buffer> b = queue_.programBuffer(k, why, &words);
    if (b == nullptr) return 0;
    const uint64_t gpuAddr = b->gpuAddress();
    if (memo != nullptr && bindingsOnce()) {
        std::lock_guard<std::mutex> g(memo->lock);
        ProgramMemo::UploadCache& u = isFs ? memo->fsUpload : memo->vsUpload;
        u.domain = queue_.serial();
        u.words = k.words;
        u.numWords = k.numWords;
        u.gpuAddress = gpuAddr;
        u.keptWords = words;
        u.buffer = b;
    }
    useOnce(*b, false);
    keepOnce(b);
    uploaded_.insert(k.words, std::move(words), gpuAddr, memo);
    return gpuAddr;
}

namespace {
uint64_t sizeClass(uint64_t bytes) {
    uint64_t c = 4096;
    while (c < bytes) c <<= 1;
    return c;
}
}  // namespace

std::shared_ptr<Buffer> CommandQueue::takeBuffer(uint64_t bytes, std::string* why, bool zero) {
    const uint64_t size = sizeClass(bytes);
    std::shared_ptr<Buffer> b;
    {
        std::lock_guard<std::mutex> g(poolLock_);
        auto it = freeBuffers_.find(size);
        if (it != freeBuffers_.end() && !it->second.empty()) {
            b = std::move(it->second.back());
            it->second.pop_back();
            freeBytes_ -= size;
        }
    }
    if (b == nullptr) return zero ? newZeroedBuffer(gpu_, size, why) : newBuffer(gpu_, size, why);
    gBuffersReused++;
    if (zero) memset(b->contents(), 0, size);   // (as a new one comes from the kernel)
    return b;
}

void CommandQueue::giveBuffer(std::shared_ptr<Buffer> b) {
    // (only one no one else holds, of a size takeBuffer makes: a piece's buffer kept elsewhere is still someone's)
    if (b == nullptr || b.use_count() != 1 || b->contents() == nullptr || b->length() != sizeClass(b->length())) return;
    std::lock_guard<std::mutex> g(poolLock_);
    if (freeBytes_ + b->length() > (32ull << 20)) return;
    freeBytes_ += b->length();
    freeBuffers_[b->length()].push_back(std::move(b));
}

std::shared_ptr<Buffer> CommandQueue::takeSlab(uint64_t bytes, std::string* why, bool zero) {
    if (!drawprof::on) return takeBuffer(bytes, why, zero);
    // (timed: a pooled slab's clearing, or a new one counted as made)
    const uint32_t made = gBuffersMade;
    const uint64_t t = drawprof::now();
    std::shared_ptr<Buffer> b = takeBuffer(bytes, why, zero);
    if (gBuffersMade != made) {
        drawprof::count(drawprof::kSlabsMade);
    } else if (zero) {
        drawprof::count(drawprof::kSlabClearTicks, drawprof::now() - t);
    }
    return b;
}

std::atomic<uint64_t> CommandQueue::serials_{0};

bool CommandQueue::stateBlock(const uint32_t* words, uint32_t count, uint64_t* address, std::shared_ptr<Buffer>* holder, std::string* why) {
    const uint64_t bytes = (4ull * std::max<uint32_t>(count, 1) + 63) & ~uint64_t(63);
    std::shared_ptr<Buffer> b;
    uint64_t offset = 0;
    {
        std::lock_guard<std::mutex> g(lock_);
        auto keep = [&](const std::shared_ptr<Buffer>& made, uint64_t length) {
            if (made == nullptr) return;
            // (past the bound, every block goes: the pipelines' sets find theirs gone and make them again here)
            if (stateKeptBytes_ + length > kStateKeptBytes) {
                stateKept_.clear();
                stateKeptBytes_ = 0;
            }
            stateKept_.push_back(made);
            stateKeptBytes_ += length;
        };
        if (bytes > kStateChunkBytes / 4) {
            b = newBuffer(gpu_, bytes, why);
            keep(b, bytes);
        } else {
            if (stateChunk_ == nullptr || kStateChunkBytes - stateUsed_ < bytes) {
                stateChunk_ = newBuffer(gpu_, kStateChunkBytes, why);
                stateUsed_ = 0;
                keep(stateChunk_, kStateChunkBytes);
            }
            b = stateChunk_;
            offset = stateUsed_;
            if (b != nullptr) stateUsed_ += bytes;
        }
    }
    if (b == nullptr) return false;
    if (b->contents() == nullptr) {
        *why = "a draw-state block's memory is not mapped for this processor";
        return false;
    }
    std::memcpy(static_cast<uint8_t*>(b->contents()) + offset, words, 4ull * count);
    *address = b->gpuAddress() + offset;
    *holder = std::move(b);
    return true;
}

size_t CommandQueue::quarantinedCount() {
    std::lock_guard<std::mutex> g(lock_);
    return quarantined_.size();
}

void CommandQueue::giveSlabs(std::vector<std::shared_ptr<Buffer>>* slabs) {
    for (auto& b : *slabs) giveBuffer(std::move(b));
    slabs->clear();
}

std::shared_ptr<Buffer> CommandQueue::programBuffer(const Kernel& k, std::string* why, std::shared_ptr<const std::vector<uint32_t>>* words) {
    const uint64_t waitFrom = drawprof::on ? drawprof::now() : 0;
    std::lock_guard<std::mutex> g(lock_);
    if (waitFrom != 0) drawprof::count(drawprof::kProgramLockTicks, drawprof::now() - waitFrom);
    const auto [first, last] = resident_.equal_range(k.words);
    for (auto it = first; it != last;) {
        const Resident& r = it->second;
        if (r.words->size() == k.numWords && std::memcmp(r.words->data(), k.words, 4ull * k.numWords) == 0) {
            if (words != nullptr) *words = r.words;
            drawprof::count(drawprof::kProgramResident);
            return r.buffer;
        }
        residentBytes_ -= 4ull * r.words->size();
        it = resident_.erase(it);   // (the pointer's words have changed: a freed program's)
    }
    // (past 64 MB of programs, the ones kept are let go: a command buffer in flight keeps its own)
    if (residentBytes_ > (64ull << 20)) {
        resident_.clear();
        residentBytes_ = 0;
    }
    drawprof::count(drawprof::kProgramUploads);
    std::shared_ptr<Buffer> b = newZeroedBuffer(gpu_, 4ull * std::max<uint32_t>(k.numWords, 1), why);
    if (b == nullptr || b->contents() == nullptr) return nullptr;
    memcpy(b->contents(), k.words, 4ull * k.numWords);
    auto kept = std::make_shared<const std::vector<uint32_t>>(k.words, k.words + k.numWords);
    if (words != nullptr) *words = kept;
    resident_.emplace(k.words, Resident{std::move(kept), b});
    residentBytes_ += 4ull * k.numWords;
    return b;
}

namespace {
// the live surface buffers, by (GPU, kernel handle): the kernel gives this client one handle per surface, so two
// Buffers over it would close it twice. The deleter takes the lock too, so that a handle the kernel hands out again
// cannot be met by a Buffer still being destroyed.
std::mutex gSurfaceLock;
// the weak reference, and a raw pointer good only while that Buffer still exists: when the weak one is expired but the
// entry is still here (under gSurfaceLock), the Buffer's deleter is blocked on this lock and has not run yet, so raw
// still points to it and its Bo still owns the handle -- enough to take the handle over before it closes it
struct SurfaceWeak {
    std::weak_ptr<Buffer> weak;
    Buffer* raw = nullptr;
};
std::map<std::pair<const Gpu*, uint32_t>, SurfaceWeak> gSurfaceBuffers;
// ... and by (GPU, surface ID), with what the kernel said of the surface: a surface wrapped again while its buffer lives
// is answered from here, no call to the kernel. The window server wraps its display's page in a texture anew for every
// frame and lets go of it after: each frame opened the surface's buffer in the kernel and closed it again, the close
// waiting for the GPU's lock beside the threads that wait for the GPU, and the next frame's wrap waiting on this lock
// for the close (waitstack=1 on the phone: 1051 samples of the render thread here, logs/072837-run.log). So the last
// kRecentSurfaces buffers wrapped are kept past their last user. A kept buffer holds its surface in the kernel, whose
// ID is not given to another surface meanwhile (MiniIOSurface: the slot frees with the surface's last holder).
struct SurfaceEntry {
    std::weak_ptr<Buffer> buffer;
    SurfaceInfo info;
};
std::map<std::pair<const Gpu*, uint32_t>, SurfaceEntry> gSurfaceIds;
//
// And more of them, up to kBusySurfaces, for kBusyNs after their last wrap: Portrait's blur goes round a dozen surfaces and
// more a picture (the camera's, the depth's, the mattes', the filters', from a pool each), a texture anew for each use, and
// opening and closing them was three fifths of its thread's time. trimSurfaceBuffers() lets go of those nothing has wrapped
// since, for a program that has stopped.
constexpr size_t kRecentSurfaces = 4, kBusySurfaces = 32;
constexpr int64_t kBusyNs = 1000000000;
struct RecentSurface {
    const Gpu* first;
    std::shared_ptr<Buffer> second;
    int64_t at;   // when it was wrapped last
};
std::vector<RecentSurface> gRecentSurfaces;   // (the last one wrapped at the back)

void dropSurfaces(int64_t now, std::vector<std::shared_ptr<Buffer>>* dropped) {
    while (gRecentSurfaces.size() > kRecentSurfaces && (gRecentSurfaces.size() > kBusySurfaces || now - gRecentSurfaces.front().at > kBusyNs)) {
        dropped->push_back(std::move(gRecentSurfaces.front().second));
        gRecentSurfaces.erase(gRecentSurfaces.begin());
    }
}

// with the lock held: B wrapped just now; what falls out of the recent ones goes to *DROPPED, let go by the caller after
// the lock (its deleter takes the lock)
void keepRecent(Gpu* gpu, const std::shared_ptr<Buffer>& b, std::vector<std::shared_ptr<Buffer>>* dropped) {
    for (auto it = gRecentSurfaces.begin(); it != gRecentSurfaces.end(); ++it) {
        if (it->second == b) {
            gRecentSurfaces.erase(it);
            break;
        }
    }
    const int64_t now = gpu->transport().nowNs();
    gRecentSurfaces.push_back(RecentSurface{gpu, b, now});
    dropSurfaces(now, dropped);
}
}  // namespace

bool trimSurfaceBuffers(Gpu& gpu) {
    std::vector<std::shared_ptr<Buffer>> dropped;   // (let go after the lock)
    std::lock_guard<std::mutex> g(gSurfaceLock);
    dropSurfaces(gpu.transport().nowNs(), &dropped);
    return gRecentSurfaces.size() > kRecentSurfaces;
}

void forgetSurfaceBuffers(const Gpu* gpu) {
    std::vector<std::shared_ptr<Buffer>> dropped;
    {
        std::lock_guard<std::mutex> g(gSurfaceLock);
        for (auto it = gRecentSurfaces.begin(); it != gRecentSurfaces.end();) {
            if (it->first == gpu) {
                dropped.push_back(std::move(it->second));
                it = gRecentSurfaces.erase(it);
            } else {
                ++it;
            }
        }
    }
    dropped.clear();   // (the deleters, each under the lock, after it)
    std::lock_guard<std::mutex> g(gSurfaceLock);
    for (auto it = gSurfaceIds.begin(); it != gSurfaceIds.end();) it = it->first.first == gpu ? gSurfaceIds.erase(it) : std::next(it);
}

void forgetSurfaceBuffer(const Gpu* gpu, const std::shared_ptr<Buffer>& b) {
    std::shared_ptr<Buffer> dropped;   // (let go after the lock)
    std::lock_guard<std::mutex> g(gSurfaceLock);
    for (auto it = gRecentSurfaces.begin(); it != gRecentSurfaces.end(); ++it) {
        if (it->first == gpu && it->second == b) {
            dropped = std::move(it->second);
            gRecentSurfaces.erase(it);
            break;
        }
    }
}

std::shared_ptr<Buffer> surfaceBuffer(Gpu& gpu, uint32_t surfaceId, SurfaceInfo* info, std::string* why) {
    std::vector<std::shared_ptr<Buffer>> dropped;   // (let go after the lock: declared before it)
    std::lock_guard<std::mutex> g(gSurfaceLock);
    const auto id = std::make_pair(static_cast<const Gpu*>(&gpu), surfaceId);
    auto known = gSurfaceIds.find(id);
    if (known != gSurfaceIds.end()) {
        if (std::shared_ptr<Buffer> b = known->second.buffer.lock()) {
            *info = known->second.info;
            keepRecent(&gpu, b, &dropped);
            return b;
        }
        gSurfaceIds.erase(known);
    }
    int error = 0;
    std::unique_ptr<Bo> bo = gpu.surfaceBo(surfaceId, info, &error);
    if (bo == nullptr) {
        *why = "IOSurface " + std::to_string(surfaceId) + ": the driver gave no buffer for it: " +
               (error == ENOENT ? std::string("no such surface") : error == ENOTSUP ? std::string("a surface around a program's own memory is not one the GPU takes") : strerror(error));
        return nullptr;
    }
    const auto key = std::make_pair(static_cast<const Gpu*>(&gpu), bo->handle());
    auto live = gSurfaceBuffers.find(key);
    if (live != gSurfaceBuffers.end()) {
        if (std::shared_ptr<Buffer> b = live->second.weak.lock()) {
            gpu.disown(std::move(bo));   // the same handle as the live Buffer's Bo: closed once, by that Bo
            gSurfaceIds[id] = SurfaceEntry{b, *info};
            keepRecent(&gpu, b, &dropped);
            return b;
        }
        // the entry is here but its Buffer is being destroyed (its deleter waits on this lock, its Bo still owns the
        // kernel handle the driver just gave us again). Neuter that Bo so its ~Bo closes nothing: our new Bo takes the
        // handle over as its one owner, instead of a second Bo being built over it and the handle closed twice.
        if (live->second.raw != nullptr) {
            gpu.disown(live->second.raw->bo());
        }
    }
    const uint64_t length = bo->size();
    std::shared_ptr<Buffer> b(new Buffer(std::move(bo), length), [key, id](Buffer* x) {
        std::lock_guard<std::mutex> g(gSurfaceLock);
        auto it = gSurfaceBuffers.find(key);
        if (it != gSurfaceBuffers.end() && it->second.weak.expired()) gSurfaceBuffers.erase(it);
        auto known = gSurfaceIds.find(id);
        if (known != gSurfaceIds.end() && known->second.buffer.expired()) gSurfaceIds.erase(known);
        delete x;
    });
    gSurfaceBuffers[key] = SurfaceWeak{b, b.get()};
    gSurfaceIds[id] = SurfaceEntry{b, *info};
    keepRecent(&gpu, b, &dropped);
    return b;
}

std::shared_ptr<Buffer> hostBuffer(Gpu& gpu, void* address, uint64_t length, std::function<void()> gone, std::string* why) {
    int error = 0;
    std::unique_ptr<Bo> bo = gpu.hostBo(address, length, &error);
    if (bo == nullptr) {
        *why = "the driver gave no buffer for " + std::to_string(length) + " bytes of the caller's own: " +
               (error == EINVAL ? std::string("not multiples of 4096") : std::string(strerror(error)));
        return nullptr;
    }
    auto b = std::make_shared<Buffer>(std::move(bo), length);
    b->setGone(std::move(gone));
    return b;
}

// --- CommandBuffer ----------------------------------------------------------------------------------------------

bool CommandBuffer::fail(const std::string& why) {
    if (error_.empty()) {
        error_ = why;
    }
    return false;
}

void CommandBuffer::stamp(uint32_t slot) {
    if (profileStamps_ == nullptr) {
        std::string why;
        profileStamps_ = queue_.takeBuffer(16 * kMaxProfiled, &why);
        if (profileStamps_ == nullptr) {
            profile_ = tuning_ = false;
            return;
        }
        memset(profileStamps_->contents(), 0, 16 * kMaxProfiled);
        keep(profileStamps_);
    }
    const uint64_t at = profileStamps_->gpuAddress() + 8ull * slot;
    if (namePasses_) stream_.waitForIdle();   // (each by itself: without it what one takes is told of a later one)
    const uint32_t w[3] = {a6xx::CP_REG_TO_MEM_0_REG(0x0980) | a6xx::CP_REG_TO_MEM_0_CNT(2) | a6xx::CP_REG_TO_MEM_0_64B, uint32_t(at),
                           uint32_t(at >> 32)};
    stream_.packet(a6xx::CP_REG_TO_MEM, w, 3);
    use(*profileStamps_, true);
}

std::shared_ptr<Buffer> CommandQueue::vscBuffer(std::string* why) {
    std::lock_guard<std::mutex> g(lock_);
    if (vsc_ == nullptr) vsc_ = newZeroedBuffer(gpu_, render::vscBytes(), why);
    return vsc_;
}

std::shared_ptr<Buffer> CommandQueue::lrzBuffer(uint64_t bytes, std::string* why) {
    std::lock_guard<std::mutex> g(lock_);
    // (a larger one in its place: the command buffers that drew with the smaller keep that)
    if (lrz_ == nullptr || lrz_->length() < bytes) lrz_ = newZeroedBuffer(gpu_, (bytes + 0xffff) & ~0xffffull, why);
    return lrz_;
}

void CommandQueue::checkVsc() {
    std::lock_guard<std::mutex> g(lock_);
    if (vsc_ == nullptr || vsc_->contents() == nullptr) return;
    const uint32_t word = *reinterpret_cast<const volatile uint32_t*>(static_cast<const uint8_t*>(vsc_->contents()) + 32ull * render::kVscDrawPitch + render::kVscOverflowAt);
    if (word != 0) vscOverflowed_ = true;
}

bool CommandQueue::preferGmem(uint64_t key) {
    std::lock_guard<std::mutex> g(lock_);
    Tune& t = tune_[key];
    t.passes++;
    // (sysmem first: a kind of pass seen once may not come again, and an untried GMEM pass is the dearer gamble -- 5 ms
    // against 0.13 for a light one)
    if (t.runs[0] == 0) return false;
    if (t.runs[1] == 0) return true;
    const bool better = t.us[1] < t.us[0];
    // (the other mode again now and then, what a pass costs drifting: every 16th pass, or every 64th when the one is
    // dearer by half -- a light pass of CoreAnimation took 5 ms in GMEM against 0.13 in sysmem)
    const double ratio = better ? t.us[0] / t.us[1] : t.us[1] / t.us[0];
    return t.passes % (ratio > 1.5 ? 64 : 16) == 0 ? !better : better;
}

CommandQueue::LikeChoice CommandQueue::likeChoice(uint64_t key, int byDraws, bool direct) {
    std::lock_guard<std::mutex> g(lock_);
    Like& t = likes_[key];
    LikeChoice c;
    t.passes++;
    const bool both = t.runs[0] >= kLikeRuns && t.runs[1] >= kLikeRuns;
    if (both && t.cycles[1] < kLikeMargin * t.cycles[0]) c.way = 1;
    if (both && t.cycles[0] < kLikeMargin * t.cycles[1] && direct) c.way = -1;
    const int own = c.way != 0 ? c.way : byDraws;
    const bool ownKnown = t.runs[own > 0] >= kLikeRuns;
    const bool other = (own < 0 || direct) && t.cycles[own > 0] >= kLikeHeavy;   // (worth trying the other way at all)
    if (t.passes % (both || (ownKnown && !other) ? kLikeEvery : kLikeSoon) != 0) return c;
    c.timed = true;
    t.timed++;
    if (!ownKnown || !other) return c;
    // (once both are known, the dearer way at every fourth time, or every sixteenth when it is dearer by half)
    const double dear = std::max(t.cycles[0], t.cycles[1]), cheap = std::min(t.cycles[0], t.cycles[1]);
    if (!both || t.timed % (dear > 1.5 * cheap ? 16 : 4) == 0) c.way = -own;
    return c;
}

void CommandQueue::likeTook(uint64_t key, bool gmem, bool broke, double cycles) {
    std::lock_guard<std::mutex> g(lock_);
    Like& t = likes_[key];
    if (broke) {
        t.runs[1] = std::max(t.runs[1], kLikeRuns);
        t.cycles[1] = std::max(t.cycles[1], 2 * t.cycles[0]);
        return;
    }
    double& avg = t.cycles[gmem ? 1 : 0];
    avg = t.runs[gmem ? 1 : 0]++ == 0 ? cycles : 0.75 * avg + 0.25 * cycles;
}

std::string CommandQueue::likeLines() {
    std::lock_guard<std::mutex> g(lock_);
    std::string out;
    for (const auto& [key, t] : likes_) {
        if (t.passes < 32 || std::max(t.cycles[0], t.cycles[1]) < kLikeHeavy) continue;
        char line[160];
        snprintf(line, sizeof line, "%08x: %u passes, %u timed; sysmem %.0fk cycles (%u), tiles %.0fk (%u)\n", unsigned(key >> 32), t.passes, t.timed,
                 t.cycles[0] / 1000, t.runs[0], t.cycles[1] / 1000, t.runs[1]);
        out += line;
    }
    return out;
}

namespace {
uint64_t kindKey(uint64_t kind, uint32_t ordinal) { return kind * 0x100000001b3ull ^ ordinal; }
}  // namespace

uint32_t CommandQueue::lastDraws(uint64_t kind, uint32_t ordinal) {
    std::lock_guard<std::mutex> g(lock_);
    auto it = lastDraws_.find(kindKey(kind, ordinal));
    return it == lastDraws_.end() ? 0 : it->second;
}

void CommandQueue::noteDraws(uint64_t kind, uint32_t ordinal, uint32_t draws, bool fetched) {
    std::lock_guard<std::mutex> g(lock_);
    lastDraws_[kindKey(kind, ordinal)] = draws;
    Peak& p = peakDraws_[kindKey(kind, ordinal)];
    if (draws >= p.draws || ++p.below >= 16) p.draws = draws, p.below = 0;
    p.sinceFetch = fetched ? 0 : p.sinceFetch + 1;
}

uint32_t CommandQueue::likelyTouched(uint64_t kind, uint32_t ordinal) {
    std::lock_guard<std::mutex> g(lock_);
    auto it = touched_.find(kindKey(kind, ordinal));
    if (it == touched_.end() || it->second.times == 0) return ~0u;
    uint32_t mask = 0;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if (it->second.at[i] != 0 && it->second.times - it->second.at[i] < kLikelyTimes) mask |= 1u << i;
    }
    return mask;
}

void CommandQueue::noteTouched(uint64_t kind, uint32_t ordinal, uint32_t touched) {
    std::lock_guard<std::mutex> g(lock_);
    Touched& t = touched_[kindKey(kind, ordinal)];
    t.times++;
    for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
        if ((touched >> i) & 1) t.at[i] = t.times;
    }
}

uint32_t CommandQueue::everFetched(uint64_t kind) {
    std::lock_guard<std::mutex> g(lock_);
    auto it = fetched_.find(kind);
    return it == fetched_.end() ? 0u : it->second;
}

void CommandQueue::noteFetched(uint64_t kind, uint32_t fetched) {
    std::lock_guard<std::mutex> g(lock_);
    fetched_[kind] |= fetched;
}

uint32_t CommandQueue::peakDraws(uint64_t kind, uint32_t ordinal) {
    std::lock_guard<std::mutex> g(lock_);
    auto it = peakDraws_.find(kindKey(kind, ordinal));
    return it == peakDraws_.end() ? 0 : it->second.draws;
}

void CommandQueue::passHistory(uint64_t kind, uint32_t ordinal, uint32_t* peak, uint32_t* last, uint32_t* likely, uint32_t* sinceFetch) {
    const uint64_t k = kindKey(kind, ordinal);
    std::lock_guard<std::mutex> g(lock_);
    if (peak != nullptr || sinceFetch != nullptr) {
        auto it = peakDraws_.find(k);
        if (peak != nullptr) *peak = it == peakDraws_.end() ? 0 : it->second.draws;
        if (sinceFetch != nullptr) *sinceFetch = it == peakDraws_.end() ? 0 : it->second.sinceFetch;
    }
    if (last != nullptr) {
        auto it = lastDraws_.find(k);
        *last = it == lastDraws_.end() ? 0 : it->second;
    }
    if (likely != nullptr) {
        auto it = touched_.find(k);
        if (it == touched_.end() || it->second.times == 0) {
            *likely = ~0u;
        } else {
            uint32_t mask = 0;
            for (uint32_t i = 0; i < kMaxColorOutputs; i++) {
                if (it->second.at[i] != 0 && it->second.times - it->second.at[i] < kLikelyTimes) mask |= 1u << i;
            }
            *likely = mask;
        }
    }
}

void CommandQueue::tuned(uint64_t key, bool gmem, double us) {
    if (!(us > 0)) return;
    std::lock_guard<std::mutex> g(lock_);
    Tune& t = tune_[key];
    double& avg = t.us[gmem ? 1 : 0];
    avg = t.runs[gmem ? 1 : 0]++ == 0 ? us : 0.75 * avg + 0.25 * us;
}

void CommandBuffer::stampStart(PassKind kind, uint32_t width, uint32_t height) {
    if (!needStamps() || profiled_.size() >= kMaxProfiled) return;
    { PassTime t{}; t.kind = kind, t.width = width, t.height = height; profiled_.push_back(std::move(t)); }
    stamp(uint32_t(2 * (profiled_.size() - 1)));
}

void CommandBuffer::stampEnd() {
    if (!needStamps() || profiled_.empty()) return;
    stamp(uint32_t(2 * (profiled_.size() - 1) + 1));
}

void CommandBuffer::idleClockTo(uint64_t at) {
    stream_.waitForIdle();
    clockTo(at);
}

void CommandBuffer::drawStamp(uint32_t slot) {
    if (drawStamps_ == nullptr) {
        std::string why;
        drawStamps_ = queue_.takeBuffer(16 * kMaxProfiledDraws, &why);
        if (drawStamps_ == nullptr) {
            profileDraws_ = false;
            return;
        }
        memset(drawStamps_->contents(), 0, 16 * kMaxProfiledDraws);
        keep(drawStamps_);
    }
    const uint64_t at = drawStamps_->gpuAddress() + 8ull * slot;
    stream_.waitForIdle();
    const uint32_t w[3] = {a6xx::CP_REG_TO_MEM_0_REG(0x0980) | a6xx::CP_REG_TO_MEM_0_CNT(2) | a6xx::CP_REG_TO_MEM_0_64B, uint32_t(at),
                           uint32_t(at >> 32)};
    stream_.packet(a6xx::CP_REG_TO_MEM, w, 3);
    use(*drawStamps_, true);
}

std::vector<CommandBuffer::DrawTime> CommandBuffer::drawTimes() const {
    std::vector<DrawTime> out = drawsProfiled_;
    if (drawStamps_ == nullptr) return out;   // (none timed: every one drawn in tiles, its time 0)
    const auto* t = static_cast<const uint64_t*>(drawStamps_->contents());
    for (size_t i = 0; i < out.size(); i++) {
        const int32_t s = out[i].slot;
        out[i].us = s >= 0 && t[2 * s + 1] > t[2 * s] ? double(t[2 * s + 1] - t[2 * s]) / 19.2 : 0.0;
    }
    return out;
}

std::vector<CommandBuffer::PassTime> CommandBuffer::passTimes() const {
    std::vector<PassTime> out = profiled_;
    if (profileStamps_ == nullptr) return {};
    const auto* t = static_cast<const uint64_t*>(profileStamps_->contents());
    for (size_t i = 0; i < out.size(); i++) {
        out[i].us = t[2 * i + 1] > t[2 * i] ? double(t[2 * i + 1] - t[2 * i]) / 19.2 : 0.0;
    }
    return out;
}

bool CommandBuffer::refuseWork(const std::string& why) {
    if (!skipRefused_) {
        return fail(why);
    }
    skipped_++;
    lastSkipped_ = why;
    return false;
}

void CommandBuffer::addCompletedHandler(std::function<void(CommandBuffer&)> handler) {
    if (status_ <= kEnqueued) {
        handlers_.push_back(std::move(handler));
    }
}

void CommandBuffer::enqueue() {
    Status expected = kNotEnqueued;
    status_.compare_exchange_strong(expected, kEnqueued);
}

void CommandBuffer::commit() {
    if (status_ > kEnqueued) {
        return;  // Metal asserts here; committing twice does nothing at all in this driver
    }
    queue_.submit(shared_from_this());
}

void CommandBuffer::waitUntilCompleted() {
    std::unique_lock<std::mutex> g(lock_);
    // (a buffer never committed is not waited for: Metal would wait forever, which helps nobody)
    done_.wait(g, [this] { return finished_ || status_ <= kEnqueued; });
}

void CommandBuffer::waitUntilScheduled() {
    std::unique_lock<std::mutex> g(lock_);
    done_.wait(g, [this] { return status_ != kCommitted; });
}


std::string CommandBuffer::drawnNames() const {
    std::string out;
    for (size_t i = 0; i < drawnCount_; i++) out += (i ? ", " : "") + drawnCopies_[i];
    return out.empty() ? "none drawn" : out + (drawnCount_ == kDrawnNames ? ", ..." : "");
}

CommandBuffer::~CommandBuffer() {
    // (a buffer never completed may be destroyed with the GPU still on it -- an error -- and its stamps are then not
    // given back; one that completed has had its readers. Nor are a quarantined one's, which has let go of its queue:
    // the GPU may still write them, and the queue may be gone)
    if (finished_ && owner_ != nullptr) {
        queue_.giveBuffer(std::move(profileStamps_));
        queue_.giveBuffer(std::move(drawStamps_));
    }
    // (the pass record and the draw streams are the processor's memory alone, which the GPU never reads: given back
    // whether the buffer finished or not, so long as the queue is still there to take them)
    if (owner_ != nullptr) {
        retirePass();
        if (sparePass_ != nullptr) {
            uploaded_.clear();
            seen_.clear();
            seenUses_.clear();
            if (draw0State_ != nullptr) draw0State_->reset();
            if (sysDraw0State_ != nullptr) sysDraw0State_->reset();
            CommandQueue::SpareRecord r{std::move(sparePass_), drawBody_.release(), drawBodySys_.release(),
                                        drawHead_.release(), drawHeadSys_.release(), std::move(draw0State_),
                                        std::move(sysDraw0State_), std::move(uploaded_), std::move(seen_), std::move(seenUses_)};
            std::lock_guard<std::mutex> g(queue_.poolLock_);
            if (queue_.spareRecords_.size() < kSpareStreams) queue_.spareRecords_.push_back(std::move(r));
        }
    }
}

void CommandBuffer::finish(Status s, bool recycle) {
    // (the queue kept alive to the end of this, whatever the handlers let go of: on the waiter's thread the waiter
    // holds it too, but a refused commit finishes on the committing thread, a deferred one on the Deferrer's)
    const std::shared_ptr<CommandQueue> queue = owner_;
    // (before anybody hears that it is done; uses_ names Bos that kept_ keeps till below)
    for (const BoUse& u : uses_) {
        if (u.write && u.bo->host()) u.bo->seenByProcessor();
    }
    unclaimUses(0);   // (one never handed over; hand has let go of the others')
    status_ = s;
    if (s == kCompleted && counts_.binnedPasses != 0) queue_.checkVsc();
    if (s == kCompleted && tuning_) {
        for (const PassTime& t : passTimes()) {
            if (t.tuneKey != 0) queue_.tuned(t.tuneKey, t.tiles != 0, t.us);
        }
    }
    if (s == kCompleted && !likeTimes_.empty()) {
        // (the clock as it is now, which is nearly always what it was a moment ago; a kernel that does not say: some clock)
        uint64_t khz = 0;
        if (queue_.gpu().param(kParamClock, &khz) != 0 || khz == 0) khz = 800000;
        for (const LikeTime& t : likeTimes_) {
            uint64_t at[2];
            memcpy(at, t.at.contents(), sizeof at);
            if (t.broke || (at[0] != 0 && at[1] > at[0])) queue_.likeTook(t.key, t.gmem, t.broke, double(at[1] - at[0]) / 19200.0 * double(khz));
        }
    }
    likeTimes_.clear();
    if (recycle) {
        // the GPU has finished with this buffer, or never had it: its slabs and the memory it kept go back, before the
        // handlers, which touch nothing of them (the stamps they may read are held apart) and may let go of the queue
        kept_.clear();
        groupsKept_ = nullptr;
        workClock_ = Piece{};   // (a piece of a slab holds all of it: a program that keeps its finished command buffers -- one
                                // autorelease pool around Geekbench's whole run -- kept 256 KB for each)
        slab_.reset();
        slabUsed_ = 0;
        slabZeroed_ = false;
        queue_.giveSlabs(&slabs_);
        keptAny_.clear();
        uploaded_.clear();
        lastProgMemo_ = nullptr;
        if (draw0State_ != nullptr) draw0State_->reset();
        if (sysDraw0State_ != nullptr) sysDraw0State_->reset();
        seen_.clear();
        seenUses_.clear();
    }
    // (when !recycle -- a wait that timed out with no reset -- kept_, slab_, slabs_ and keptAny_ stay referenced so none
    // of their memory is freed or pooled while the GPU may still be reading it; the queue quarantines the whole buffer)
    for (auto& h : handlers_) {
        h(*this);
    }
    handlers_.clear();
    {
        std::lock_guard<std::mutex> g(lock_);
        finished_ = true;
    }
    done_.notify_all();
}

uint64_t CommandBuffer::holeAddress(std::string* why) {
    if (holeAddress_ != 0) return holeAddress_;
    std::shared_ptr<Buffer> b = queue_.borderColorBuffer(why);
    if (b == nullptr) return 0;
    useOnce(*b, false);
    keepOnce(b);
    holeAddress_ = b->gpuAddress() + render::kTableHoleAt;
    return holeAddress_;
}

// A fill or a copy sets nothing up, so a command buffer that began with one ran it on both of the A7xx's command threads: the
// one behind copied and filled again over what the other had gone on to write there (graph_test's heap_shared, one time in
// four after other work: the tail of a buffer held what a later fill had put under it).
void CommandBuffer::beginSubmission() {
    if (stream_.gen7()) gen7::selectThread(stream_);
}

bool CommandBuffer::ensureHwInit(std::string* why) {
    if (hwInited_) return true;
    std::shared_ptr<Buffer> b = queue_.borderColorBuffer(why);
    if (b == nullptr) return false;
    useOnce(*b, false);
    keepOnce(b);
    render::encodeHwInit(stream_, b->gpuAddress());
    hwInited_ = true;
    return true;
}

void CommandBuffer::clockTo(uint64_t at) {
    const uint32_t w[3] = {a6xx::CP_REG_TO_MEM_0_REG(0x0980) | a6xx::CP_REG_TO_MEM_0_CNT(2) | a6xx::CP_REG_TO_MEM_0_64B, uint32_t(at),
                           uint32_t(at >> 32)};
    stream_.packet(a6xx::CP_REG_TO_MEM, w, 3);
}

bool CommandBuffer::cutIfDue(std::string* why) {
    if (counts_.dispatches == 0 && counts_.draws == 0 && counts_.passes == 0 && workClock_.buffer == nullptr) {
        if (!piece(64, &workClock_, why)) return false;
        memset(workClock_.contents(), 0, 16);
        clockTo(workClock_.gpuAddress());
    }
    const uint32_t every = queue_.cutEvery();
    if (every == 0 || counts_.draws != 0 || counts_.passes != 0 || ++sinceCut_ <= every || !hwInited_) return true;
    // (as a submission ends, and the next dispatch writes what one begins with)
    uint32_t flags = kFlushUche | kFlushWfi;
    if (ccuColorDirty_ || drawsNeedEndCcu_) flags |= kFlushCcuColor;
    if (ccuDepthDirty_ || drawsNeedEndDepth_) flags |= kFlushCcuDepth;
    if (!emitFlush(flags, why)) return false;
    stream_.waitMemWrites();
    stream_.waitForIdle();
    cuts_.push_back(uint32_t(stream_.words().size()));
    beginSubmission();
    sinceCut_ = 1;
    hwInited_ = false;
    return true;
}

uint64_t CommandBuffer::flushScratchAddress(std::string* why) {
    if (flushScratch_ == 0) {
        Piece p;
        if (!piece(64, &p, why)) return 0;
        memset(p.contents(), 0, 64);
        flushScratch_ = p.gpuAddress();
    }
    return flushScratch_;
}

bool CommandBuffer::emitFlush(uint32_t flags, std::string* why) {
    if (flags == 0) return true;
    // Never invalidate a CCU that still holds dirty lines (tu6_emit_flushes).
    if ((flags & kInvalCcuColor) && ccuColorDirty_) flags |= kFlushCcuColor;
    if ((flags & kInvalCcuDepth) && ccuDepthDirty_) flags |= kFlushCcuDepth;
    if (namePasses_) {
        sync_.hazardColor += !!(flags & kFlushCcuColor);
        sync_.readColor += !!(flags & kReadColor);
        sync_.hazardIdle += !!(flags & kFlushWfi);
        sync_.readIdle += !!(flags & kReadIdle);
    }
    const bool g7 = stream_.gen7();
    auto emitEv = [&](a6xx::vgt_event_type e) {
        if (g7) {
            gen7::event(stream_, e);
        } else {
            uint32_t w = a6xx::eventWrite0(e, false);
            stream_.packet(a6xx::CP_EVENT_WRITE, &w, 1);
        }
    };
    auto emitEvTs = [&](a6xx::vgt_event_type e, uint64_t slotOffset) -> bool {
        if (g7) {
            gen7::event(stream_, e);
            return true;
        }
        const uint64_t base = flushScratchAddress(why);
        if (base == 0) return false;
        const uint64_t addr = base + slotOffset;
        uint32_t w[4] = {a6xx::eventWrite0(e, false), uint32_t(addr), uint32_t(addr >> 32), 1};
        stream_.packet(a6xx::CP_EVENT_WRITE, w, 4);
        return true;
    };
    auto clearDomain = [&](uint8_t bit) {
        for (auto& kv : hazards_) kv.second.dirty &= uint8_t(~bit);
    };
    if (flags & kFlushCcuColor) {
        if (!emitEvTs(a6xx::PC_CCU_FLUSH_COLOR_TS, 0)) return false;
        clearDomain(kDirtyCcuColor);
        ccuColorDirty_ = false;
        drawsNeedEndCcu_ = false;
    }
    if (flags & kFlushCcuDepth) {
        if (!emitEvTs(a6xx::PC_CCU_FLUSH_DEPTH_TS, 4)) return false;
        clearDomain(kDirtyCcuDepth);
        ccuDepthDirty_ = false;
        drawsNeedEndDepth_ = false;
    }
    if (flags & kInvalCcuColor) {
        emitEv(a6xx::PC_CCU_INVALIDATE_COLOR);
        clearDomain(kDirtySysmemForCcu);
    }
    if (flags & kInvalCcuDepth) {
        emitEv(a6xx::PC_CCU_INVALIDATE_DEPTH);
        clearDomain(kDirtySysmemForDepth);
    }
    if (flags & kFlushUche) {
        if (!emitEvTs(a6xx::CACHE_FLUSH_TS, 8)) return false;
        clearDomain(kDirtyUche);
        ucheDirty_ = false;
        workNeedsEndCache_ = false;
    }
    if (flags & kInvalUche) {
        emitEv(a6xx::CACHE_INVALIDATE);
        clearDomain(kDirtySysmemForUche);
    }
    if ((flags & kInvalCche) && g7 && !(flags & kInvalUche)) {
        stream_.packet(gen7::CP_CCHE_INVALIDATE, nullptr, 0);
    }
    if (flags & kWaitMemWrites) {
        stream_.waitMemWrites();
    }
    if (flags & kFlushWfi) {
        stream_.waitForIdle();
        readSinceWfi_.clear();
        if (open_ != nullptr) open_->seenPassReads.clear();
    }
    if (flags & kFlushWaitMe) {
        stream_.waitForMe();
    }
    return true;
}

bool CommandBuffer::flushAllDirty(std::string* why) {
    uint32_t flags = 0;
    if (ccuColorDirty_ || drawsNeedEndCcu_) flags |= kFlushCcuColor;
    if (ccuDepthDirty_ || drawsNeedEndDepth_) flags |= kFlushCcuDepth;
    if (ucheDirty_ || workNeedsEndCache_) flags |= kFlushUche;
    return emitFlush(flags, why);
}

uint32_t CommandBuffer::hazardReadUche(const Bo* bo) const {
    if (bo == nullptr) return 0;
    const auto it = hazards_.find(bo);
    if (it == hazards_.end()) return 0;
    const uint8_t d = it->second.dirty;
    uint32_t flags = 0;
    if (d & kDirtyCcuColor) flags |= kFlushCcuColor | kInvalUche | kFlushWfi;
    if (d & kDirtyCcuDepth) flags |= kFlushCcuDepth | kInvalUche | kFlushWfi;
    if (d & kDirtySysmemForUche) flags |= kInvalUche | kFlushWfi;
    if (d & kDirtyUche) flags |= kInvalCche | kFlushWfi;
    if (flags && namePasses_) flags |= kReadIdle | ((flags & kFlushCcuColor) ? uint32_t(kReadColor) : 0u);
    return flags;
}

uint32_t CommandBuffer::hazardWriteUche(const Bo* bo) const {
    if (bo == nullptr) return 0;
    uint32_t flags = 0;
    const auto it = hazards_.find(bo);
    if (it != hazards_.end()) {
        const uint8_t d = it->second.dirty;
        if (d & kDirtyCcuColor) flags |= kFlushCcuColor | kInvalUche | kFlushWfi;
        if (d & kDirtyCcuDepth) flags |= kFlushCcuDepth | kInvalUche | kFlushWfi;
        if (d & kDirtySysmemForUche) flags |= kInvalUche | kFlushWfi;
        if (d & kDirtyUche) flags |= kFlushWfi;
    }
    if (readSinceWfi_.count(bo) != 0) flags |= kFlushWfi;
    return flags;
}

uint32_t CommandBuffer::hazardReadCp(const Bo* bo) const {
    if (bo == nullptr) return 0;
    const auto it = hazards_.find(bo);
    if (it == hazards_.end()) return 0;
    const uint8_t d = it->second.dirty;
    uint32_t flags = 0;
    if (d & kDirtyUche) flags |= kFlushUche | kFlushWfi | kFlushWaitMe;
    if (d & kDirtyCcuColor) flags |= kFlushCcuColor | kFlushWfi | kFlushWaitMe;
    if (d & kDirtyCcuDepth) flags |= kFlushCcuDepth | kFlushWfi | kFlushWaitMe;
    if (d & kDirtySysmemForUche) flags |= kFlushWfi | kFlushWaitMe;
    if (flags && namePasses_) flags |= kReadIdle | ((flags & kFlushCcuColor) ? uint32_t(kReadColor) : 0u);
    return flags;
}

uint32_t CommandBuffer::hazardColorAttachment(const Texture& t, uint32_t level, uint32_t slice, bool gmem) const {
    const Bo* bo = &t.buffer()->bo();
    uint32_t flags = 0;
    const auto it = hazards_.find(bo);
    if (it != hazards_.end()) {
        const uint8_t d = it->second.dirty;
        if (gmem) {
            if (d & kDirtyUche) flags |= kFlushUche | kFlushWfi;
            if (d & kDirtyCcuColor) flags |= kFlushCcuColor | kFlushWfi;
            if (d & kDirtyCcuDepth) flags |= kFlushCcuDepth | kFlushWfi;
        } else {
            if (d & kDirtyUche) flags |= kFlushUche | kInvalCcuColor | kFlushWfi;
            if (d & kDirtySysmemForCcu) flags |= kInvalCcuColor | kFlushWfi;
            if (d & kDirtyCcuDepth) flags |= kFlushCcuDepth | kInvalCcuColor | kFlushWfi;
            if (d & kDirtyCcuColor) {
                const uint64_t base = t.levelAddress(level) + (slice != 0 ? uint64_t(slice) * t.sliceBytes() : 0);
                const uint32_t pitch = uint32_t(t.level(level).pitch);
                const uint32_t fmt = uint32_t(t.format());
                if (it->second.ccuBase != base || it->second.ccuPitch != pitch || it->second.ccuFormat != fmt) {
                    flags |= kFlushCcuColor | kInvalCcuColor | kFlushWfi;
                }
            }
        }
    }
    if (readSinceWfi_.count(bo) != 0) flags |= kFlushWfi;
    return flags;
}

uint32_t CommandBuffer::hazardDepthAttachment(const Texture& t) const {
    const Bo* bo = &t.buffer()->bo();
    uint32_t flags = 0;
    const auto it = hazards_.find(bo);
    if (it != hazards_.end()) {
        const uint8_t d = it->second.dirty;
        if (d & kDirtyUche) flags |= kFlushUche | kInvalCcuDepth | kFlushWfi;
        if (d & kDirtySysmemForDepth) flags |= kInvalCcuDepth | kFlushWfi;
        if (d & kDirtyCcuColor) flags |= kFlushCcuColor | kInvalCcuDepth | kFlushWfi;
    }
    if (readSinceWfi_.count(bo) != 0) flags |= kFlushWfi;
    return flags;
}

void CommandBuffer::markUcheWrite(const Bo* bo) {
    if (bo == nullptr) return;
    hazards_[bo].dirty |= kDirtyUche;
    ucheDirty_ = true;
}

void CommandBuffer::markCcuColorWrite(const Texture& t, uint32_t level, uint32_t slice) {
    const Bo* bo = &t.buffer()->bo();
    BoHazard& h = hazards_[bo];
    h.dirty |= kDirtyCcuColor;
    h.ccuBase = t.levelAddress(level) + (slice != 0 ? uint64_t(slice) * t.sliceBytes() : 0);
    h.ccuPitch = uint32_t(t.level(level).pitch);
    h.ccuFormat = uint32_t(t.format());
    ccuColorDirty_ = true;
    drawnTargets_.insert(bo);
}

void CommandBuffer::markCcuDepthWrite(const Bo* bo) {
    if (bo == nullptr) return;
    hazards_[bo].dirty |= kDirtyCcuDepth;
    ccuDepthDirty_ = true;
}

void CommandBuffer::markSysmemWrite(const Bo* bo, bool staleCcu) {
    if (bo == nullptr) return;
    uint8_t bits = kDirtySysmemForUche;
    if (staleCcu) bits |= kDirtySysmemForCcu | kDirtySysmemForDepth;
    hazards_[bo].dirty |= bits;
}

void CommandBuffer::noteRead(const Bo* bo) {
    if (bo != nullptr) readSinceWfi_.insert(bo);
}

bool CommandBuffer::copy(const Buffer& from, uint64_t fromOffset, const Buffer& to, uint64_t toOffset, uint64_t length) {
    closePass();
    if (status_ > kEnqueued) {
        return fail("copy after commit");
    }
    if (fromOffset > from.length() || length > from.length() - fromOffset || toOffset > to.length() ||
        length > to.length() - toOffset) {
        return fail("copy outside a buffer");
    }
    if (length == 0) {
        return true;
    }
    std::string why;
    const bool cheap = cheapBreaks();
    if (fromOffset % 4 || toOffset % 4 || length % 4) {
        // the command processor moves words; a copy of bytes goes through the 2D engine instead (a pass of its own).
        // MapKit's snapshot service copies rows of 2 bytes into its textures.
        if (cheap && !ensureHwInit(&why)) return fail(why);
        Piece table;
        if (!piece(render::kTableBytes, &table, &why)) {
            return fail(std::string("no memory for the copy's table: ") + why);
        }
        if (cheap) {
            const uint32_t flags = hazardReadUche(&from.bo()) | hazardWriteUche(&to.bo()) |
                                   (hazards_.count(&to.bo()) && (hazards_[&to.bo()].dirty & (kDirtyCcuColor | kDirtyCcuDepth))
                                        ? (kFlushCcuColor | kFlushCcuDepth | kFlushWfi)
                                        : 0u);
            if (!emitFlush(flags, &why)) return fail(why);
        }
        render::Options o;
        if (cheap) {
            o.batchStart = false;
            o.ccuCntl = false;
        }
        pm4::Stream added(stream_.chipId());   // (the chip this buffer was made for: asked again, a stopped GPU answers 0)
        render::encodeBytes(added, from.gpuAddress() + fromOffset, to.gpuAddress() + toOffset, length, table.gpuAddress(), table.contents(), o, cheap);
        appendStream(stream_, added);
        use(from, false);
        use(to, true);
        if (cheap) {
            noteRead(&from.bo());
            markSysmemWrite(&to.bo(), false);
            drawsNeedEndCcu_ = true;
            workNeedsEndCache_ = true;
        }
        return true;
    }
    if (cheap) {
        uint32_t flags = hazardReadCp(&from.bo());
        const auto it = hazards_.find(&to.bo());
        if (it != hazards_.end()) {
            const uint8_t d = it->second.dirty;
            if (d & kDirtyUche) flags |= kFlushUche | kFlushWfi | kFlushWaitMe;
            if (d & kDirtyCcuColor) flags |= kFlushCcuColor | kFlushWfi | kFlushWaitMe;
            if (d & kDirtyCcuDepth) flags |= kFlushCcuDepth | kFlushWfi | kFlushWaitMe;
            if (d & kDirtySysmemForUche) flags |= kFlushWfi | kFlushWaitMe;
        }
        if (readSinceWfi_.count(&to.bo()) != 0) flags |= kFlushWfi | kFlushWaitMe;
        if (!emitFlush(flags, &why)) return fail(why);
    }
    uint64_t words = length / 4, done = 0;
    while (done < words) {
        uint32_t n = uint32_t(std::min<uint64_t>(words - done, kMemcpyMax));
        stream_.memcpy(to.gpuAddress() + toOffset + 4 * done, from.gpuAddress() + fromOffset + 4 * done, n);
        // what comes after may read what this wrote: the copy lands before the next packet is taken
        stream_.waitMemWrites();
        stream_.waitForMe();
        done += n;
    }
    use(from, false);
    use(to, true);
    if (cheap) {
        noteRead(&from.bo());
        markSysmemWrite(&to.bo(), true);
    }
    return true;
}

bool CommandBuffer::fill(const Buffer& b, uint64_t offset, uint64_t length, uint8_t value) {
    closePass();
    if (status_ > kEnqueued) {
        return fail("fill after commit");
    }
    if (offset % 4 || length % 4) {
        return fail("fill of " + std::to_string(length) + " bytes at " + std::to_string(offset) +
                    ": the command processor writes words, so both must be multiples of 4");
    }
    if (offset > b.length() || length > b.length() - offset) {
        return fail("fill outside the buffer");
    }
    if (length == 0) {
        return true;
    }
    if (cheapBreaks()) {
        uint32_t flags = 0;
        const auto it = hazards_.find(&b.bo());
        if (it != hazards_.end()) {
            const uint8_t d = it->second.dirty;
            if (d & kDirtyUche) flags |= kFlushUche | kFlushWfi | kFlushWaitMe;
            if (d & kDirtyCcuColor) flags |= kFlushCcuColor | kFlushWfi | kFlushWaitMe;
            if (d & kDirtyCcuDepth) flags |= kFlushCcuDepth | kFlushWfi | kFlushWaitMe;
            if (d & kDirtySysmemForUche) flags |= kFlushWfi | kFlushWaitMe;
        }
        if (readSinceWfi_.count(&b.bo()) != 0) flags |= kFlushWfi | kFlushWaitMe;
        std::string why;
        if (!emitFlush(flags, &why)) return fail(why);
    }
    uint32_t word = uint32_t(value) * 0x01010101u;
    uint64_t words = length / 4, base = b.gpuAddress() + offset;
    // the first words written as they are, ...
    uint32_t head = uint32_t(std::min<uint64_t>(words, kFillHead));
    std::vector<uint32_t> pattern(head, word);
    stream_.memWrite(base, pattern.data(), head);
    stream_.waitMemWrites();
    stream_.waitForMe();
    // ... and the rest copied from what is already filled, twice as much each time
    uint64_t have = head;
    while (have < words) {
        uint32_t n = uint32_t(std::min<uint64_t>(std::min<uint64_t>(have, words - have), kMemcpyMax));
        stream_.memcpy(base + 4 * have, base, n);
        stream_.waitMemWrites();
        stream_.waitForMe();
        have += n;
    }
    use(b, true);
    if (cheapBreaks()) {
        markSysmemWrite(&b.bo(), true);
    }
    return true;
}

// --- CommandQueue -----------------------------------------------------------------------------------------------

std::shared_ptr<CommandQueue> CommandQueue::make(Gpu& gpu, std::string* why) {
    if (chipInfo(gpu.chipId()) == nullptr) {
        *why = "no command-generation table for this chip ID";
        return nullptr;
    }
    uint32_t id = 0;
    int e = gpu.newQueue(0, &id);
    if (e != 0) {
        *why = std::string("the driver gave no submission queue: ") + strerror(e);
        return nullptr;
    }
    std::shared_ptr<CommandQueue> q(new CommandQueue(gpu, id));
    q->thread_ = std::thread([p = q.get(), orphaned = q->orphaned_] { p->waiter(orphaned); });
    return q;
}

CommandQueue::~CommandQueue() {
    {
        std::lock_guard<std::mutex> g(lock_);
        quit_ = true;
    }
    changed_.notify_all();
    if (thread_.get_id() == std::this_thread::get_id()) {
        // the last reference went on the waiter's own thread, after a completed handler let go of the caller's: the
        // thread cannot join itself (std::terminate). Nothing is in flight (each one in flight holds the queue), and the
        // waiter returns as soon as this does, touching nothing of the queue.
        *orphaned_ = true;
        thread_.detach();
    } else if (thread_.joinable()) {
        thread_.join();
    }
    idle_.clear();
    gpu_.closeQueue(id_);
}

std::shared_ptr<CommandBuffer> CommandQueue::commandBuffer() {
    std::shared_ptr<CommandBuffer> cb(new CommandBuffer(shared_from_this()));
    {
        std::lock_guard<std::mutex> g(poolLock_);
        if (!spareRecords_.empty()) {
            SpareRecord& r = spareRecords_.back();
            cb->sparePass_ = std::move(r.pass);   // (its streams set to this buffer's chip as a pass opens: draw)
            cb->drawBody_.adopt(std::move(r.body));
            cb->drawBodySys_.adopt(std::move(r.bodySys));
            cb->drawHead_.adopt(std::move(r.head));
            cb->drawHeadSys_.adopt(std::move(r.headSys));
            cb->draw0State_ = std::move(r.draw0State);
            cb->sysDraw0State_ = std::move(r.sysDraw0State);
            cb->uploaded_ = std::move(r.uploaded);
            cb->seen_ = std::move(r.seen);
            cb->seenUses_ = std::move(r.seenUses);
            spareRecords_.pop_back();
        }
    }
    std::lock_guard<std::mutex> g(lock_);
    if (!spareStreams_.empty()) {
        cb->stream_.adopt(std::move(spareStreams_.back()));
        spareStreams_.pop_back();
    }
    cb->beginSubmission();
    return cb;
}

std::shared_ptr<Texture> CommandQueue::nullTexture(std::string* why) {
    std::lock_guard<std::mutex> g(lock_);
    if (null_ == nullptr) {
        TextureDesc d;
        d.format = PixelFormat::kRGBA8Unorm;
        std::shared_ptr<Texture> t = Texture::make(gpu_, d, why);
        // (written, not taken as the kernel's fresh zeros: the zero is the claim, so it is put there in so many words)
        const uint32_t zero = 0;
        if (t == nullptr || !t->replace(0, 0, 1, 1, &zero, 4, why)) return nullptr;
        null_ = std::move(t);
    }
    return null_;
}

std::shared_ptr<Buffer> CommandQueue::borderColorBuffer(std::string* why) {
    std::lock_guard<std::mutex> g(lock_);
    if (borderColors_ == nullptr) {
        std::shared_ptr<Buffer> b = newZeroedBuffer(gpu_, 4096, why);
        if (b == nullptr || b->contents() == nullptr) return nullptr;
        writeBorderColors(static_cast<uint8_t*>(b->contents()));
        borderColors_ = std::move(b);
    }
    return borderColors_;
}

namespace {
// the A635's SP cores and fibers an SP (freedreno_devices.py, the 7c+ Gen 3 entry: num_ccu 2, fibers_per_sp 128 * 2 * 16)
constexpr uint32_t kFibersPerSp = 128 * 2 * 16;
}  // namespace

std::shared_ptr<Buffer> CommandQueue::privateMemory(uint32_t bytes, bool perWave, PrivateMemory* out, std::string* why) {
    std::lock_guard<std::mutex> g(lock_);
    const int l = perWave ? 1 : 0;
    if (privatePerFiber_[l] < bytes) {
        uint32_t perFiber = 512;
        while (perFiber < bytes) perFiber *= 2;
        const uint64_t perSp = (uint64_t(perFiber) * kFibersPerSp + 4095) & ~uint64_t(4095);
        const auto* info = chipInfo(gpu_.chipId());
        if (info == nullptr) {   // (a stopped GPU answers 0: no table for it)
            *why = "the GPU did not say which chip it is (stopped?)";
            return nullptr;
        }
        std::shared_ptr<Buffer> b = newZeroedBuffer(gpu_, perSp * info->numCcu, why);
        if (b == nullptr) return nullptr;
        private_[l].push_back(std::move(b));
        privatePerFiber_[l] = perFiber;
    }
    const uint32_t perFiber = privatePerFiber_[l];
    out->address = private_[l].back()->gpuAddress();
    out->perFiber = perFiber;
    out->perSp = uint32_t((uint64_t(perFiber) * kFibersPerSp + 4095) & ~uint64_t(4095));
    out->perWave = perWave;
    return private_[l].back();
}

size_t CommandQueue::idleCommandBuffers() {
    std::lock_guard<std::mutex> g(lock_);
    return idle_.size();
}

std::unique_ptr<Bo> CommandQueue::takeCommandBo(size_t bytes, int* error) {
    {
        std::lock_guard<std::mutex> g(lock_);
        for (auto it = idle_.begin(); it != idle_.end(); ++it) {
            if ((*it)->size() >= bytes) {
                std::unique_ptr<Bo> bo = std::move(*it);
                idle_.erase(it);
                return bo;
            }
        }
    }
    return gpu_.newBo(std::max(bytes, kCommandBo), kBoGpuReadOnly | kBoWriteCombined, error);
}

void CommandQueue::submit(std::shared_ptr<CommandBuffer> cb) {
    cb->committedAt_ = gpu_.transport().nowNs();
    if (!cb->error_.empty()) {
        cb->finish(CommandBuffer::kError);   // a blit that was refused: nothing of it reaches the GPU
        return;
    }
    cb->closePass();   // the last pass's tail
    if (cb->namePasses_) cb->sync_.endColor = cb->ccuColorDirty_ || cb->drawsNeedEndCcu_;
    {
        std::string why;
        if (!cb->flushAllDirty(&why)) {
            cb->error_ = std::move(why);
            cb->finish(CommandBuffer::kError);
            return;
        }
    }
    // every command buffer ends with the GPU idle: what Metal's completion promises, that the work is done
    cb->stream_.waitMemWrites();
    cb->stream_.waitForIdle();
    if (cb->workClock_.buffer != nullptr) {
        cb->clockTo(cb->workClock_.gpuAddress() + 8);
        cb->use(*cb->workClock_.buffer, true);
    }
    const std::vector<uint32_t>& w = cb->stream_.words();
    if (cb->namePasses_ && cb->stream_.gen7()) {
        auto& s = cb->sync_;
        for (size_t i = 0; i < w.size();) {
            const auto h = pm4::decode(w[i]);
            if (h.count >= w.size() - i) break;
            if (h.kind == pm4::Header::kCommand) {
                s.idle += h.opcode == pm4::kWaitForIdle;
                s.reg += h.opcode == a6xx::CP_WAIT_REG_MEM;
                s.mem += h.opcode == a6xx::CP_WAIT_MEM_GTE;
                if (h.opcode == gen7::CP_EVENT_WRITE7 && h.count) {
                    const unsigned ev = w[i + 1] & 255;
                    s.color += ev == gen7::CCU_CLEAN_COLOR;
                    s.depth += ev == gen7::CCU_CLEAN_DEPTH;
                    s.cache += ev == gen7::CACHE_CLEAN;
                    s.resolve += ev == gen7::CCU_RESOLVE_CLEAN;
                }
            }
            i += 1 + h.count;
        }
    }
    // the stream as runs the GPU's IB_SIZE can count, cut between packets: one IB1 a run, run in order (a stream of
    // more than 2^20 words -- some thousands of draws in one command buffer -- was handed over as one, and the command
    // processor ran its size modulo 2^20)
    std::vector<std::pair<uint32_t, uint32_t>> runs;
    if (cb->cuts_.empty()) {
        runs = pm4::ibRuns(w);
    } else {
        // (one run a piece, unless a piece is longer than a run can be: then all of it in one submission, as ever)
        uint32_t from = 0;
        for (uint32_t at : cb->cuts_) {
            runs.emplace_back(from, at - from);
            from = at;
        }
        runs.emplace_back(from, uint32_t(w.size()) - from);
        for (const auto& r : runs) {
            if (r.second > pm4::kMaxIbWords) {
                cb->cuts_.clear();
                runs = pm4::ibRuns(w);
                break;
            }
        }
    }
    if (cb->cuts_.empty() && runs.size() > Gpu::kMaxSubmitCmds) {
        cb->error_ = "a command stream of " + std::to_string(w.size()) + " words: more than the " + std::to_string(Gpu::kMaxSubmitCmds) +
                     " indirect buffers of " + std::to_string(pm4::kMaxIbWords) + " words one submission takes";
        cb->finish(CommandBuffer::kError);
        return;
    }
    cb->claimUses();   // (every use is known: nothing is recorded past here)
    for (auto& r : runs) r.first *= 4;   // (in bytes into the command buffer's memory)
    cb->runs_ = std::move(runs);
    int error = 0;
    cb->commands_ = takeCommandBo(4 * w.size(), &error);
    if (cb->commands_ == nullptr) {
        cb->error_ = std::string("no memory for the command stream: ") + strerror(error);
        cb->finish(CommandBuffer::kError);
        return;
    }
    // the stream is written in order, as write-combined memory wants it, and read back by nobody
    memcpy(cb->commands_->cpu(), w.data(), 4 * w.size());
    std::unique_lock<std::mutex> g(lock_);  // the fences of one queue are handed out in commit order
    // (its words are in the GPU's buffer now: the memory goes to the next command buffer, a few kept at most)
    if (spareStreams_.size() < kSpareStreams) spareStreams_.push_back(cb->stream_.release());
    cb->status_ = CommandBuffer::kCommitted;
    if (!cb->cuts_.empty() || feeding_) {
        // in pieces, each handed over once the last is done: not on the thread that commits, which goes on at once
        feed_.push_back(std::move(cb));
        if (!feeding_) {
            feeding_ = true;
            g.unlock();
            std::thread([q = shared_from_this()] { q->feeder(); }).detach();
        }
        return;
    }
    g.unlock();
    hand(std::move(cb));
}

void CommandQueue::feeder() {
#if defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
#endif
    std::unique_lock<std::mutex> g(lock_);
    while (!feed_.empty()) {
        std::shared_ptr<CommandBuffer> cb = std::move(feed_.front());
        feed_.pop_front();
        g.unlock();
        hand(std::move(cb));
        g.lock();
    }
    feeding_ = false;
}

std::atomic<int32_t> CommandQueue::whole_{0};
std::atomic<int64_t> CommandQueue::wholeDone_{0};

void CommandQueue::giveWay() {
    const int64_t from = gpu_.transport().nowNs();
    for (;;) {
        const int64_t now = gpu_.transport().nowNs();
        if (now - from >= kGiveWayNs) return;
        const int64_t quiet = now - wholeDone_.load(std::memory_order_acquire);
        if (whole_.load(std::memory_order_acquire) <= 0 && (quiet < 0 || quiet >= kQuietNs)) return;
        std::this_thread::sleep_for(std::chrono::microseconds(500));
    }
}

void CommandQueue::hand(std::shared_ptr<CommandBuffer> cb) {
    int e = 0;
    const size_t last = cb->cuts_.size();
    cb->faultsAtCommit_ = gKernelTrim.load(std::memory_order_relaxed) ? gpu_.faultsSeen() : gpu_.faults();
    for (size_t i = 0; i < last && e == 0; i++) {
        // (the lock let go between them: the queue is asked other things meanwhile, and whoever commits waits for none of it)
        giveWay();
        e = gpu_.submit(id_, *cb->commands_, {cb->runs_[i]}, cb->uses_, &cb->fence_);
    }
    if (last != 0) giveWay();
    if (e != 0 && cb->fence_ != 0) (void)gpu_.wait(id_, cb->fence_, kPatienceNs);   // (the pieces before the refused one run out of its memory)
    std::unique_lock<std::mutex> g(lock_);  // the fences of one queue are handed out in commit order
    if (e == 0) {
        if (last == 0) whole_.fetch_add(1, std::memory_order_acq_rel);
        e = last != 0 ? gpu_.submit(id_, *cb->commands_, {cb->runs_[last]}, cb->uses_, &cb->fence_)
                      : gpu_.submit(id_, *cb->commands_, cb->runs_, cb->uses_, &cb->fence_);
    }
    if (e != 0) {
        if (last == 0) whole_.fetch_sub(1, std::memory_order_acq_rel);
        cb->error_ = std::string("the driver refused the submission: ") + strerror(e);
        idle_.push_back(std::move(cb->commands_));
        g.unlock();                         // (the handlers may commit more: not under the queue's lock)
        cb->finish(CommandBuffer::kError);
        return;
    }
    cb->unclaimUses(cb->fence_);
    {
        std::lock_guard<std::mutex> s(cb->lock_);
        cb->status_ = CommandBuffer::kScheduled;
    }
    cb->done_.notify_all();
    inFlight_.push_back(std::move(cb));
    changed_.notify_all();
}

void CommandQueue::waiter(const std::shared_ptr<bool>& orphaned) {
#if defined(__APPLE__)
    // At the class Metal's own completion thread has. Made by std::thread it had the default one, and in the Control
    // Center's closing, every core busy with the animation, it went without a core for some 350 ms: the window
    // server's buffers had run in 11-18 ms each, and their completions all came at once at the end of that.
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    std::unique_lock<std::mutex> g(lock_);
    for (;;) {
        changed_.wait(g, [this] { return quit_ || !inFlight_.empty(); });
        if (inFlight_.empty()) {
            return;  // quitting, and nothing left in flight
        }
        std::shared_ptr<CommandBuffer> cb = inFlight_.front();
        // (the queue held while this one is finished and put away: its handlers may let go of every other reference)
        std::shared_ptr<CommandQueue> self = cb->owner_;
        g.unlock();
        // The kernel tells a GPU that hangs from one with much to do, and gives the first up itself (which FAULTS counts, and
        // the fence passes): a wait that ran out is work that goes on, its own or another program's before it. A kernel
        // that has given the GPU up for the run answers each of these at once.
        int e = ETIMEDOUT;
        for (int turn = 0; e == ETIMEDOUT && turn < kPatienceTurns && (turn == 0 || gpu_.faults() == cb->faultsAtCommit_); turn++) {
            e = gpu_.wait(id_, cb->fence_, kPatienceNs);
        }
        cb->completedAt_ = gpu_.transport().nowNs();
        if (cb->cuts_.empty()) {
            wholeDone_.store(cb->completedAt_, std::memory_order_release);
            whole_.fetch_sub(1, std::memory_order_acq_rel);
        }
        // A fence that passed is not yet a submission that ran. When the kernel resets a hung GPU (gpu_recover=1) it
        // gives up everything the GPU had been given, the hung submission and those behind it in the ring, by setting
        // the fence word to the last submission's number -- so their waits end as if they had run (hakios_gpu_recover:
        // "submissions up to N are given up as done"). FAULTS counts the resets; one more since the commit says so.
        uint64_t faults = gpu_.faults();
        bool givenUp = faults > cb->faultsAtCommit_;
        if (e == 0 && givenUp) {
            cb->error_ = "given up by a reset of the GPU (it hung on this submission or on one before it): not run; submission " +
                         std::to_string(cb->fence_) + ", its programs: " + cb->drawnNames();
            e = EIO;
        } else if (e == ETIMEDOUT) {
            cb->error_ = givenUp ? "the GPU did not finish it: it hung, and the kernel has reset it (reset " +
                                       std::to_string(faults) + " of this run); submission " + std::to_string(cb->fence_) +
                                       ", its programs: " + cb->drawnNames()
                                 : "the GPU did not finish it in a minute, or is not answering; without gpu_recover=1 the "
                                   "kernel waits for nothing again in this run";
        } else if (e != 0) {
            cb->error_ = std::string("waiting for it failed: ") + strerror(e);
        } else if (cb->workClock_.buffer != nullptr && cb->cuts_.empty() && cb->counts_.draws == 0 && cb->counts_.dispatches > 1) {
            uint64_t t[2];
            memcpy(t, cb->workClock_.contents(), sizeof(t));
            const double us = t[1] > t[0] && t[0] != 0 ? double(t[1] - t[0]) / 19.2 : 0;
            if (us > kLongUs) setCutEvery(std::max(1u, uint32_t(cb->counts_.dispatches * kPieceUs / us)));
        }
        // a timeout with no reset means the GPU is still able to be running this submission: its command BO, slabs and
        // stamp buffers must not be reused or freed under it
        const bool poisoned = (e == ETIMEDOUT && !givenUp);
        if (poisoned) {
            // held for the queue's life; its commands_ and buffers are never touched again. Put there before its
            // handlers run and its waiters wake, so that what they ask of the queue then says so (quarantinedCount
            // read after waitUntilCompleted found it not there yet, now and then)
            g.lock();
            quarantined_.push_back(cb);
            g.unlock();
        }
        cb->finish(e == 0 ? CommandBuffer::kCompleted : CommandBuffer::kError, !poisoned);
        g.lock();
        inFlight_.pop_front();
        if (poisoned) {
            cb->owner_.reset();           // (self holds the queue to the end of this turn)
        } else if (cb->commands_ != nullptr) {
            idle_.push_back(std::move(cb->commands_));
        }
        g.unlock();
        // The buffer let go of first (its stamps go back to the queue's pool, which SELF keeps), then the queue: SELF
        // may be the last reference, and the queue's destructor then runs here, on this thread, and says so through
        // ORPHANED -- after which nothing of the queue may be touched.
        cb.reset();
        self.reset();
        if (*orphaned) return;
        g.lock();
    }
}

}  // namespace arcturus::engine
