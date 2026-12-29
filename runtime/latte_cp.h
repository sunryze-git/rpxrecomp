// Latte command processor. All queue and register access is serialized by the caller.
#pragma once
#include <optional>
#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <utility>
#include <vector>

namespace gx2 { struct DisplayListTracker; }

namespace latte {

// Contiguous FIFO for bursts of CP work. Compact only when at least half the storage is free.
template <class T>
class Queue {
    std::vector<T> items;
    size_t first{};
public:
    auto begin() { return items.begin()+first; }
    auto end() { return items.end(); }
    size_t size() const { return items.size()-first; }
    bool empty() const { return first == items.size(); }
    T &front() { return items[first]; }
    void clear() { items.clear(); first = 0; }
    void push_back(T value) {
        if (first && items.size() == items.capacity() && first >= size()) {
            items.erase(items.begin(),begin());
            first = 0;
        }
        items.push_back(std::move(value));
    }
    void pop_front() {
        items[first++] = {};
        if (empty()) clear();
    }
};

using Map = uint8_t *(*)(uint32_t address, uint32_t bytes);
using Clock = uint64_t (*)();

// Render backends reported by TCLGetInfo. GX2 waits for an occlusion counter from each one.
inline constexpr uint32_t kRenderBackends = 2;
// A ZPASS_DONE write covers one 8-byte counter per backend, 16 bytes apart.
inline constexpr uint32_t kOcclusionSpan = 16 * (kRenderBackends - 1) + 8;

enum class Result { Idle, Busy, Waiting, Fault };

struct ColorTarget {
    uint32_t address, pitch, height, format, array_mode, number_type, component_swap, write_mask;
    // CB_COLORn_INFO BLEND_BYPASS: the target takes the shader color unblended.
    bool blend_bypass;
};
struct Draw {
    uint32_t opcode = 0, primitive = 0, count = 0, instances = 0, index_type = 0, address = 0;
    // Packet bytes are borrowed only for the duration of the draw callback.
    std::span<const uint8_t> immediate{};
    bool indexed() const { return address || opcode == 0x2E; }
    ColorTarget color{};
    uint32_t fetch = 0, vertex = 0, pixel = 0;
};

// The submission the calling thread's command processor is executing, or 0 outside one. A
// WAIT_REG_MEM it blocks on starts a new one. GPU writes to guest memory are ordered by it.
uint64_t current_submission();
void set_current_submission(uint64_t);
// Monotonic per-thread epoch bumped on every WAIT_REG_MEM ordering boundary (including already-satisfied memory waits).
uint64_t memory_wait_epoch();

// OcclusionSample::work for a sample in commands that are not submitted yet. The command
// processor replaces it with the work of its next submission.
inline constexpr uint64_t kNextSubmission = UINT64_MAX;

struct OcclusionSample {
    uint64_t work = 0;
    uint64_t samples = 0;
    std::shared_ptr<void> state;
    uint64_t (*resolve)(const std::shared_ptr<void> &) = nullptr;
};

struct StreamCallbacks {
    void (*request)(){};
    void (*publish)(uint64_t done){};
    void (*saved)(uint32_t address, uint32_t size){};
    // A bounded flush for the host caches only. It reaches no texture or render target.
    void (*host_range)(uint32_t address, uint32_t size){};
};

// What an idle processor keeps between submissions.
struct ProcessorState {
    struct Fixed {
        uint64_t submitted, retired, draws, syncs, events, stream_needed, stream_written, sampled_clock;
        uint32_t read_index, write_index, index_type, instances, load_enable, shadow_enable;
        std::array<uint32_t, 8> shadow_base;
        uint32_t predicate_address, predicate_active, predicate_draw_visible, predicate_wait_hint;
        std::array<uint32_t, 0x40000 / 4> registers;
    } fixed;
    std::vector<uint32_t> open_queries;
    std::vector<std::pair<uint32_t, uint64_t>> queries, query_samples;
};

class Processor {
public:
    using DrawSink = void (*)(Processor &);
    using TextureInvalidate = void (*)(uint32_t address, uint32_t size);
    using TextureCacheInvalidate = void (*)();
    using WaitWork = void (*)();
    using SampleOcclusion = std::optional<uint64_t> (*)(bool begin);
    using QueueOcclusion = std::optional<OcclusionSample> (*)(bool begin);
    using SubmitWork = uint64_t (*)(bool wait);
    using CompletedWork = uint64_t (*)();
    Processor(Map map, Clock clock, DrawSink draw_sink = nullptr, TextureInvalidate invalidate = nullptr,
              WaitWork wait_work = nullptr, SampleOcclusion sample_occlusion = nullptr,
              SubmitWork submit_work = nullptr, CompletedWork completed_work = nullptr,
              TextureCacheInvalidate invalidate_texture_cache = nullptr, QueueOcclusion queue_occlusion = nullptr,
              StreamCallbacks stream_callbacks = {});
    ~Processor();
    void set_display_list_tracker(std::weak_ptr<gx2::DisplayListTracker> tracker);
    uint64_t display_list_hits() const { return list_hits; }
    uint64_t display_list_compiles() const { return list_compiles; }
    uint64_t display_list_invalidations() const { return list_invalidations; }
    bool static_pages_synced() const { return synced_batch == batch_id(); }
    bool submit(std::span<const uint8_t> bytes, uint32_t flags, uint64_t &timestamp);
    bool submit_owned(std::vector<uint8_t> bytes, uint32_t flags, uint64_t &timestamp);
    void recycle_submissions(std::vector<std::vector<uint8_t>> &pool);
    Result pump(unsigned budget);
    // A worker can combine several bursts and assign all deferred writes at its submission boundary.
    // Once `stop` is set, it returns before starting another submission, but always works on one.
    Result run(unsigned budget, const std::atomic<bool> *stop = nullptr);
    void assign_unsubmitted(uint64_t work);
    void submit_unsubmitted();
    uint32_t read(uint32_t offset) const;
    uint32_t reg(uint32_t offset) const { return registers[offset / 4]; }
    uint64_t batch_id() const { return batch_epoch.load(std::memory_order_relaxed); }
    uint64_t instance_id() const { return cp_id; }
    uint32_t queued_word_count() const { return queued_words; }
    void reset();
    // No queued submission, open indirect buffer or pending writeback.
    bool idle() const;
    // Valid only while idle.
    ProcessorState save_state() const;
    // Drops unfinished submissions. The caller has finished the GPU work and published its writes.
    void restore_state(const ProcessorState &);
    void mark_all_dirty();

    struct DirtyState {
        uint16_t attrib = 0xFFFFu;
        uint16_t tex[3] = {0xFFFFu, 0xFFFFu, 0xFFFFu};
        uint16_t sampler[3] = {0xFFFFu, 0xFFFFu, 0xFFFFu};
        uint32_t ubo[3] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
        uint8_t cb = 0xFFu;
        uint8_t blend = 0xFFu;
        bool db = true;
        bool vs_regs = true;
        bool ps_regs = true;
        bool vs_prog = true, ps_prog = true, fs_prog = true, gs_prog = true;
        bool viewport = true, scissor = true, clip = true, raster = true;
        uint8_t ucp_mask = 0x3F;
        bool depth_state = true, blend_common = true, alpha = true;
        bool stream_out = true, draw_params = true, gs_rings = true;
        uint64_t shader_regs_gen = 1;
        uint64_t alu_gen[2] = {1, 1};
        uint64_t border_gen[2] = {1, 1};
        uint64_t loop_gen[2] = {1, 1};
        bool operator==(const DirtyState &) const = default;
    };
    DirtyState dirty{};
    const uint32_t *resource(unsigned slot) const {
        return registers.data() + 0x38000 / 4 + 7 * slot;
    }
    const uint32_t *sampler(unsigned slot) const {
        return registers.data() + 0x3C000 / 4 + 3 * slot;
    }
    const uint32_t *alu_constants(bool vertex) const {
        return registers.data() + (vertex ? 0x31000 : 0x30000) / 4;
    }
    const uint32_t *loop_constants(bool vertex) const {
        return registers.data() + (vertex ? 0x3E280 : 0x3E200) / 4;
    }
    const uint32_t *border_colors(unsigned stage) const {
        return registers.data() + (0xA400 + 0x200 * stage) / 4;
    }
    bool write(uint32_t offset, uint32_t value);
    uint32_t take_interrupt();
    uint32_t take_writeback_interrupt();
    void publish_completed_writes();
    void publish_completed_writes(uint64_t done);
    bool has_pending_writes() const { return pending_writes.load(std::memory_order_acquire); }
    uint64_t next_writeback();
    enum class Wait { Writeback, Register, Memory };
    Wait wait_reason = Wait::Writeback;
    uint64_t blocked_work = 0;
    // Decides whether a WAIT_REG_MEM ends, given whether its condition holds. Capture records the
    // moment and replay repeats it. blocked says whether the wait had stopped the processor.
    bool (*wait_gate)(bool satisfied, bool &blocked) = nullptr;
    bool has_unsubmitted_writes() const { return unsubmitted_writes; }
    struct StreamSaveRange {
        uint32_t first{UINT32_MAX}, last{};
        void add(uint32_t word) {
            if (word < first) first = word;
            if (word+3 > last) last = word+3;
        }
        bool overlaps(uint32_t address, uint32_t size) const {
            return size && address <= last && uint64_t(address)+size > first;
        }
    };
    StreamSaveRange stream_save_range() const { return stream_saves.load(std::memory_order_acquire); }
    bool resolve_stream_save(uint32_t address, uint32_t size);
    ColorTarget color_target(unsigned slot) const;

    uint64_t submitted = 0, retired = 0, draws = 0, syncs = 0, events = 0;
    uint64_t stream_needed = 0, stream_written = 0;
    Draw last_draw;
    uint32_t fault_header = 0, fault_address = 0;
    const char *error = nullptr;

private:
    struct Submission {
        std::vector<uint8_t> bytes;
        uint64_t stamp;
        bool interrupt;
    };
    struct CompiledDisplayList;
    struct DisplayListCache;
    struct Cursor {
        const uint8_t *data;
        uint32_t address, words, pos;
        CompiledDisplayList *compiled{};
        uint32_t op_pos{};
        uint64_t checked_epoch{};
        uint64_t verify_run{};
    };
    std::weak_ptr<gx2::DisplayListTracker> list_tracker;
    std::unique_ptr<DisplayListCache> display_lists;
    uint64_t list_hits{}, list_compiles{}, list_invalidations{};
    std::atomic<bool> list_writes{};
    bool lists_synced{};
    bool unsynced_submissions{};
    uint64_t synced_batch{};
    uint64_t run_seq{};
    void evict_display_list(gx2::DisplayListTracker &tracker, uint64_t key, CompiledDisplayList *entry);
    void advance_batch(bool preserve_sync = true);
    void note_guest_write(uint32_t address, uint32_t size);
    void sync_surface(uint32_t control, uint32_t units, uint32_t base);
    void sync_display_lists();
    bool overlaps_shadow(uint32_t address, uint32_t size) const;
    void update_shadow_bounds();
    // The tracker is the one run() locked once for the whole burst.
    void lookup_display_list(Cursor &, gx2::DisplayListTracker *tracker);
    Result replay(Cursor &, unsigned &budget, gx2::DisplayListTracker *tracker);
    Result call_ib(Cursor &, uint32_t address, uint32_t words, gx2::DisplayListTracker *tracker);
    Result draw(uint32_t opcode, uint32_t count, uint32_t initiator, uint32_t address,
                std::span<const uint8_t> immediate);

    Map map;
    Clock clock;
    DrawSink draw_sink;
    TextureInvalidate invalidate;
    WaitWork wait_work{};
    SampleOcclusion sample_occlusion{};
    SubmitWork submit_work{};
    CompletedWork completed_work{};
    TextureCacheInvalidate invalidate_texture_cache{};
    QueueOcclusion queue_occlusion{};
    StreamCallbacks stream_callbacks;
    struct Writeback {
        uint64_t work, data;
        uint32_t address, size, mode;
        bool clock, interrupt;
        bool occlusion = false, occ_begin = false;
        std::shared_ptr<void> occ_state;
        uint64_t (*occ_resolve)(const std::shared_ptr<void> &) = nullptr;
        bool stream_save{};
        bool unsubmitted_query_end() const {
            return work == kNextSubmission && occlusion && !occ_begin && occ_resolve;
        }
        // Bytes written to memory. An occlusion job's size covers only the first backend's
        // counter, so pending-write checks keep treating its begin and end as separate.
        uint32_t span() const { return occlusion ? kOcclusionSpan : size; }
        bool overlaps(uint32_t addr, uint32_t bytes) const {
            for (unsigned i = 0; i < (occlusion ? kRenderBackends : 1); ++i) {
                const uint64_t first = uint64_t(address)+16*i;
                if (size && first < uint64_t(addr)+bytes && addr < first+size) return true;
            }
            return false;
        }
    };
    mutable std::mutex wb_lock;
    std::atomic<bool> pending_writes{false};
    std::atomic<StreamSaveRange> stream_saves{};
    std::atomic<bool> pending_interrupts{false};
    std::atomic<bool> pending_wb_interrupts{false};
    Queue<Writeback> writebacks;
    Queue<uint32_t> wb_interrupts;
    std::vector<Writeback> ready_writes;
    void write_words(uint32_t start_reg, const uint8_t *src, uint32_t n);
    void mark_dirty(uint32_t offset);
    void write_side_effects(uint32_t offset, uint32_t value);
    void writeback_memory(const Writeback &);
    static void store_occlusion(uint8_t *dst, uint64_t sample, uint32_t mode);
    void writeback(const Writeback &);
    void push_interrupt(uint32_t source);
    bool wait_for_writeback(uint32_t address, uint32_t bytes);
    bool forward_writeback_u32(uint32_t address, uint32_t mode, uint32_t &value);
    // Writebacks waiting for kNextSubmission. Only the command processor's thread queues or assigns them.
    bool unsubmitted_writes = false;
    void wait_for_gpu();
    // Parse-time open occlusion query begin addresses; resolved begin/sample maps are guarded by wb_lock.
    std::set<uint32_t> open_queries;
    std::map<uint32_t, uint64_t> queries, query_samples;
    struct {
        uint32_t address;
        bool active, draw_visible, wait_hint;
    } predicate{};
    bool pending_query_clear(uint32_t address, bool begin);
    bool predicated_out();
    std::array<uint32_t, 0x40000 / 4> registers{};
    // packet()'s host copy of the body it decodes: up to the header count field's 0x4000 words.
    std::array<uint8_t, 0x4000 * 4> packet_body;
    Queue<Submission> queue;
    std::vector<std::vector<uint8_t>> recycled;
    std::vector<Cursor> stack;
    Queue<uint32_t> interrupts;
    uint32_t queued_words = 0, read_index = 0, write_index = 0;
    uint32_t index_type = 0, instances = 1;
    uint64_t sampled_clock = 0;
    uint32_t load_enable = 0, shadow_enable = 0;
    std::array<uint32_t, 8> shadow_base{};
    // Bounds of all enabled shadow banks, so most overlap tests cost two compares.
    uint64_t shadow_lo{UINT64_MAX}, shadow_hi{0};
    // Host mapping of each bank's whole shadow area, or null when part of it is unmapped. The
    // caller's mappings only grow while the processor lives, so a successful map stays valid.
    std::array<uint8_t *, 8> shadow_host{};
    std::array<uint32_t, 8> shadow_len{};
    std::atomic<uint64_t> batch_epoch{1};
    uint64_t cp_id = 0;
    uint64_t started = 0;
    uint64_t memory_waits = 0;
    bool waited = false;
    Result packet(Cursor &cursor, gx2::DisplayListTracker *tracker);
    Result fail(const char *reason);
};

}
