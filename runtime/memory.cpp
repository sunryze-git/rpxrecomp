// coreinit heaps: the base heaps, expanded heaps, frame heaps and unit heaps.
#include "kernel.h"
#include "runtime.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <vector>

namespace {

constexpr uint32_t kMem1Base = 0xF4000000, kMem1Size = 0x02000000;
constexpr uint32_t kMem2End = 0x50000000;
constexpr uint32_t kHeaderSize = 0x80;
constexpr uint32_t kZeroOnAlloc = 1;
constexpr uint32_t kUnitHeaderSize = 0x48, kUnitFreeList = 0x40, kUnitBlockSize = 0x44;

struct Heap {
    bool frame = false;
    uint32_t handle = 0, start = 0, end = 0, flags = 0;
    Arena blocks;                                         // expanded heap
    uint32_t head = 0, tail = 0;                          // frame heap
    std::vector<std::array<uint32_t, 3>> states;          // frame heap: tag, head, tail
    uint32_t unit_size = 0;
    std::vector<bool> unit_allocated;
};

struct HeapTable {
    std::map<uint32_t, std::unique_ptr<Heap>> heaps;
    uint32_t mem1 = 0, mem2 = 0, foreground = 0;
};
ProcessLocal<HeapTable> g_heap_table;

uint32_t create_heap(bool frame, uint32_t base, uint32_t size, uint32_t flags) {
    auto heap = std::make_unique<Heap>();
    heap->frame = frame;
    heap->handle = base;
    heap->start = base + kHeaderSize;
    heap->end = (base + size) & ~3u;
    heap->flags = flags;
    heap->head = heap->start;
    heap->tail = heap->end;
    heap->blocks.init(heap->start, heap->end - heap->start);
    st32(base, frame ? 0x46524D48 : 0x45585048);
    st32(base + 0x18, heap->start);                       // MEMHeapHeader dataStart, dataEnd
    st32(base + 0x1C, heap->end);
    g_heap_table->heaps[base] = std::move(heap);
    return base;
}

Heap *heap_at(uint32_t handle) {
    auto found = g_heap_table->heaps.find(handle);
    if (found == g_heap_table->heaps.end()) fatal("%08X is not a heap", handle);
    return found->second.get();
}

uint32_t finish_alloc(Heap *heap, uint32_t addr, uint32_t size) {
    if (addr && (heap->flags & kZeroOnAlloc)) memset(MEM(addr), 0, size);
    return addr;
}

uint32_t exp_alloc(Heap *heap, uint32_t size, int32_t align) {
    return finish_alloc(heap, heap->blocks.alloc(size, align), size);
}

uint32_t frame_alloc(Heap *heap, uint32_t size, int32_t align) {
    uint32_t alignment = std::max<uint32_t>(align < 0 ? -align : align, 4);
    size = (size + 3) & ~3u;
    if (align < 0) {
        uint32_t addr = (heap->tail - size) & ~(alignment - 1);
        if (size > heap->tail - heap->head || addr < heap->head) return 0;
        heap->tail = addr;
        return finish_alloc(heap, addr, size);
    }
    uint32_t addr = (heap->head + alignment - 1) & ~(alignment - 1);
    if (addr < heap->head || addr > heap->tail || size > heap->tail - addr) return 0;
    heap->head = addr + size;
    return finish_alloc(heap, addr, size);
}

uint32_t default_alloc(uint32_t size, int32_t align) { return exp_alloc(heap_at(g_heap_table->mem2), size, align); }

} // namespace

void memory_init(uint32_t mem2_base) {
    mem_commit(mem2_base, kMem2End - mem2_base);
    mem_commit(kMem1Base, kMem1Size);
    mem_commit(kernel::kBucketBase, kernel::kBucketSize);
    g_heap_table->mem2 = create_heap(false, mem2_base, kMem2End - mem2_base, 0);
    g_heap_table->mem1 = create_heap(true, kMem1Base, kMem1Size, 0);
    g_heap_table->foreground = create_heap(true, kernel::kBucketBase, kernel::kBucketFreeAreaSize, 0);
}

HLE(default_heap_alloc) { RETURN(default_alloc(ARG(0), 4)); }
HLE(default_heap_alloc_aligned) { RETURN(default_alloc(ARG(0), (int32_t)ARG(1))); }
HLE(default_heap_free) {
    if (ARG(0)) heap_at(g_heap_table->mem2)->blocks.free(ARG(0));
}
static HleInternal internal_default_alloc("default_heap_alloc");
static HleInternal internal_default_alloc_aligned("default_heap_alloc_aligned");
static HleInternal internal_default_free("default_heap_free");
static HleData data_MEMAllocFromDefaultHeap("MEMAllocFromDefaultHeap", [](uint32_t addr) { st32(addr, hle_address("default_heap_alloc")); });
static HleData data_MEMAllocFromDefaultHeapEx("MEMAllocFromDefaultHeapEx", [](uint32_t addr) { st32(addr, hle_address("default_heap_alloc_aligned")); });
static HleData data_MEMFreeToDefaultHeap("MEMFreeToDefaultHeap", [](uint32_t addr) { st32(addr, hle_address("default_heap_free")); });

HLE(MEMGetBaseHeapHandle) {
    switch (ARG(0)) {
    case 0: RETURN(g_heap_table->mem1);
    case 1: RETURN(g_heap_table->mem2);
    case 8: RETURN(g_heap_table->foreground);
    default: RETURN(0);
    }
}

HLE(OSGetForegroundBucket) {
    auto [base, size] = kernel::foreground_bucket(current_process());
    if (ARG(0)) st32(ARG(0), base);
    if (ARG(1)) st32(ARG(1), size);
    RETURN(base || size);
}

// (address out, size out): the foreground bucket's region 1 (coreinit 0x02115E7C), where the
// outgoing title places the sound that plays through a launch. No address in the background.
HLE(__OSGetTransitionAudioBuffer) {
    constexpr uint32_t kTransitionAudioOffset = 0x02C00000, kTransitionAudioSize = 0x900000;
    uint32_t base = kernel::foreground_bucket(current_process()).first;
    uint32_t addr = base ? base + kTransitionAudioOffset : 0;
    if (ARG(0)) st32(ARG(0), addr);
    if (ARG(1)) st32(ARG(1), kTransitionAudioSize);
    RETURN(addr != 0);
}
// The size tells the next title's AXInit that transition audio plays (snd_core 0x0210B16C). The
// host's AXInit leaves the host's transition stream alone, so it is not kept.
HLE_UNLOCKED(__OSSetTransitionAudioSize) {}

HLE(OSGetMemBound) {
    uint32_t addr, size;
    if (ARG(0) == 1) {
        addr = kMem1Base;
        size = kMem1Size;
    } else if (ARG(0) == 2) {
        Heap *heap = heap_at(g_heap_table->mem2);
        addr = heap->start;
        size = heap->end - heap->start;
    } else {
        RETURN(0xFFFFFFFF);
    }
    if (ARG(1)) st32(ARG(1), addr);
    if (ARG(2)) st32(ARG(2), size);
    RETURN(0);
}

HLE(OSAllocFromSystem) { RETURN(system_arena().alloc(ARG(0), (int32_t)ARG(1))); }
HLE(OSFreeToSystem) { system_arena().free(ARG(0)); }

HLE(MEMCreateExpHeapEx) { RETURN(create_heap(false, ARG(0), ARG(1), ARG(2))); }
HLE(MEMDestroyExpHeap) {
    uint32_t handle = ARG(0);
    g_heap_table->heaps.erase(handle);
    RETURN(handle);
}
HLE(MEMAllocFromExpHeapEx) { RETURN(exp_alloc(heap_at(ARG(0)), ARG(1), (int32_t)ARG(2))); }
HLE(MEMFreeToExpHeap) {
    if (ARG(1)) heap_at(ARG(0))->blocks.free(ARG(1));
}
HLE(MEMGetAllocatableSizeForExpHeapEx) { RETURN(heap_at(ARG(0))->blocks.largest_free((int32_t)ARG(1))); }
HLE(MEMGetTotalFreeSizeForExpHeap) { RETURN(heap_at(ARG(0))->blocks.total_free()); }
HLE(MEMGetSizeForMBlockExpHeap) {
    for (auto &[handle, heap] : g_heap_table->heaps)
        if (uint32_t size = heap->blocks.block_size(ARG(0))) RETURN(size);
    RETURN(0);
}

HLE(MEMCreateUnitHeapEx) {
    uint32_t base = ARG(0), size = ARG(1), block_size = ARG(2);
    int32_t requested_alignment = (int32_t)ARG(3);
    if (!base || !block_size || requested_alignment <= 0) RETURN(0);
    uint64_t alignment = std::max(requested_alignment, 4);
    if (alignment & (alignment - 1)) RETURN(0);

    uint64_t handle = (uint64_t(base) + 3) & ~3ull;
    uint64_t limit = (uint64_t(base) + size) & ~3ull;
    uint64_t start = (handle + kUnitHeaderSize + alignment - 1) & ~(alignment - 1);
    uint64_t stride = (uint64_t(block_size) + alignment - 1) & ~(alignment - 1);
    if (limit > UINT32_MAX || start >= limit || stride > limit - start) RETURN(0);

    uint32_t count = (limit - start) / stride;
    auto heap = std::make_unique<Heap>();
    heap->handle = handle;
    heap->start = start;
    heap->end = start + count * stride;
    heap->flags = ARG(4) & 0xffff;
    heap->unit_size = stride;
    heap->unit_allocated.resize(count);

    memset(MEM(heap->handle), 0, kUnitHeaderSize);
    st32(heap->handle, 0x554E5448); // UNTH
    st32(heap->handle + 0x18, heap->start);
    st32(heap->handle + 0x1c, heap->end);
    st32(heap->handle + 0x30, heap->flags);
    st32(heap->handle + kUnitFreeList, heap->start);
    st32(heap->handle + kUnitBlockSize, heap->unit_size);
    for (uint32_t block = heap->start; block < heap->end; block += heap->unit_size) {
        uint32_t next = block + heap->unit_size;
        st32(block, next == heap->end ? 0 : next);
    }
    g_heap_table->heaps[handle] = std::move(heap);
    RETURN(handle);
}

HLE(MEMAllocFromUnitHeap) {
    Heap *heap = heap_at(ARG(0));
    if (!heap->unit_size) RETURN(0);
    uint32_t list = heap->handle + kUnitFreeList, block = ld32(list);
    // The head is guest memory: only one of the heap's blocks may index unit_allocated.
    uint32_t offset = block - heap->start;
    if (!block || offset >= heap->end - heap->start || offset % heap->unit_size) RETURN(0);
    st32(list, ld32(block));
    heap->unit_allocated[offset / heap->unit_size] = true;
    RETURN(finish_alloc(heap, block, heap->unit_size));
}

HLE(MEMFreeToUnitHeap) {
    if (!ARG(1)) return;
    Heap *heap = heap_at(ARG(0));
    uint32_t block = ARG(1), offset = block - heap->start;
    if (!heap->unit_size || offset >= heap->end - heap->start || offset % heap->unit_size) return;
    uint32_t index = offset / heap->unit_size;
    if (!heap->unit_allocated[index]) return;

    uint32_t list = heap->handle + kUnitFreeList;
    st32(block, ld32(list));
    st32(list, block);
    heap->unit_allocated[index] = false;
}

HLE(MEMDestroyUnitHeap) {
    uint32_t handle = ARG(0);
    auto found = g_heap_table->heaps.find(handle);
    if (found == g_heap_table->heaps.end() || !found->second->unit_size) RETURN(0);
    g_heap_table->heaps.erase(found);
    RETURN(handle);
}

HLE(MEMCreateFrmHeapEx) { RETURN(create_heap(true, ARG(0), ARG(1), ARG(2))); }
HLE(MEMDestroyFrmHeap) {
    uint32_t handle = ARG(0);
    g_heap_table->heaps.erase(handle);
    RETURN(handle);
}
HLE(MEMAllocFromFrmHeapEx) { RETURN(frame_alloc(heap_at(ARG(0)), ARG(1), (int32_t)ARG(2))); }
HLE(MEMFreeToFrmHeap) {
    Heap *heap = heap_at(ARG(0));
    if (ARG(1) & 1) heap->head = heap->start;
    if (ARG(1) & 2) heap->tail = heap->end;
}
HLE(MEMGetAllocatableSizeForFrmHeapEx) {
    Heap *heap = heap_at(ARG(0));
    int32_t align = (int32_t)ARG(1);
    uint32_t alignment = std::max<uint32_t>(align < 0 ? -align : align, 4);
    uint32_t head = (heap->head + alignment - 1) & ~(alignment - 1);
    RETURN(head < heap->tail ? heap->tail - head : 0);
}
HLE(MEMRecordStateForFrmHeap) {
    Heap *heap = heap_at(ARG(0));
    // The host keeps the records, which on the console take up the heap.
    if (heap->states.size() >= 0x10000) RETURN(0);
    heap->states.push_back({ARG(1), heap->head, heap->tail});
    RETURN(1);
}
HLE(MEMFreeByStateToFrmHeap) {
    Heap *heap = heap_at(ARG(0));
    while (!heap->states.empty()) {
        auto [tag, head, tail] = heap->states.back();
        heap->states.pop_back();
        if (ARG(1) == 0 || tag == ARG(1)) {
            heap->head = head;
            heap->tail = tail;
            RETURN(1);
        }
    }
    RETURN(0);
}

// The locked cache: a small scratch area that programs copy to and from in 32-byte blocks.
namespace {
constexpr uint32_t kLockedCacheBase = 0xFFC00000, kLockedCacheSize = 0x4000;
struct LockedCache {
    Arena arena;
    bool dma = false;
};
ProcessLocal<LockedCache> g_locked_cache;

void locked_cache_copy(PPCContext *c) {
    const uint64_t bytes = uint64_t(ARG(2) ? ARG(2) : 128) * 32;
    if (bytes > UINT32_MAX) return;
    uint8_t *dst = mapped_memory(ARG(0), bytes), *src = mapped_memory(ARG(1), bytes);
    if (dst && src) memmove(dst, src, bytes);
}
} // namespace

HLE(LCEnableDMA) {
    if (!g_locked_cache->arena.size) {
        mem_commit(kLockedCacheBase, kLockedCacheSize);
        g_locked_cache->arena.init(kLockedCacheBase, kLockedCacheSize);
    }
    g_locked_cache->dma = true;
    RETURN(1);
}
HLE(LCDisableDMA) { g_locked_cache->dma = false; }
HLE(LCIsDMAEnabled) { RETURN(g_locked_cache->dma); }
HLE(LCGetUnallocated) { RETURN(g_locked_cache->arena.largest_free(0x200)); }
HLE(LCGetMaxSize) { RETURN(kLockedCacheSize); }
HLE(LCAlloc) { RETURN(g_locked_cache->arena.alloc((ARG(0) + 0x1FF) & ~0x1FFu, 0x200)); }
HLE(LCDealloc) { g_locked_cache->arena.free(ARG(0)); }
HLE_UNLOCKED(LCLoadDMABlocks) { locked_cache_copy(c); }
HLE_UNLOCKED(LCStoreDMABlocks) { locked_cache_copy(c); }
HLE_UNLOCKED(LCWaitDMAQueue) {}
