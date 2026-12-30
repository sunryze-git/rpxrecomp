// A title's shaders compiled before it asks for them: their SPIR-V, and what the driver made of it.
#pragma once
#include "gx2_vk_pipeline.h"
#include "shader_files.h"
#include <filesystem>
#include <map>
#include <span>

namespace gx2::vk {
// The most SPIR-V to compile in advance for one stage, and what all workers together may have in the driver. Its time
// and memory grow much faster than the size: shaders of 1.3 MB took RADV 18 to 43 s each, and Turnip minutes and
// gigabytes. The title compiles larger ones when it needs them.
constexpr size_t max_prepared_words = (1u << 20) / sizeof(uint32_t);
// The largest driver cache of one stage. RADV's took up to 145 KB in Mario Kart 8.
constexpr size_t max_prepared_driver = 16u << 20;
struct PreparedLimits {
    size_t bytes = size_t(1) << 30, stages = size_t(1) << 17;
};

// Two files next to a pipeline archive. One holds the stages, each with a driver cache of its own, and only grows.
// The other says where they are and is replaced as a whole. Only that one is read when a title starts, and a stage
// when it is needed, so neither the start nor the memory depends on the size of the set.
class PreparedShaders {
public:
    // Compressed and padded to words. The offset and sizes are in bytes.
    struct Part {
        StageDigest check;
        uint32_t offset, packed, size;
    };
    enum class State : uint32_t { Missing, Ready, TooLarge, Failed };
    struct Stage {
        State state;
        Part spirv, driver;
    };
    // A damaged or missing index gives an empty set. Stages outside the data file or the size limits are missing.
    explicit PreparedShaders(const std::filesystem::path &archive, PreparedLimits limits = {});
    // Must come before add, skip and save. Throws when another process is writing the set. A set at a limit starts
    // over when its last preparation left many stages unused, because the title may not have those any more.
    void open_for_writing();
    size_t size() const { return ready_stages.load(std::memory_order_relaxed); }
    // False while the preparation has work left.
    bool complete() const { return finished; }
    State state(const StageDigest &digest) const;
    // Whether both parts can be read. Reads the files the first time. A stage found damaged, here or below, is missing
    // from then on.
    bool intact(const StageDigest &digest);
    // Whether the stage's driver data was unpacked before.
    bool checked(const StageDigest &digest) const;
    // Nothing when the stage is missing or its SPIR-V is damaged.
    std::vector<uint32_t> spirv(const StageDigest &digest);
    // The data of its driver cache, or nothing.
    std::vector<std::byte> driver(const StageDigest &digest);
    // False when the set is full.
    bool add(const StageDigest &digest, std::span<const uint32_t> spirv, std::span<const std::byte> driver);
    // Notes why the stage has to be compiled by the title.
    void skip(const StageDigest &digest, State reason);
    // Makes what was added part of the set. When that fails, the set stays as it was after the last call.
    bool save(bool complete);

private:
    struct Close {
        void operator()(FILE *file) const { fclose(file); }
    };
    // Used means unpacked or written since the set was opened.
    struct Known {
        Stage stage;
        bool used{};
    };
    const PreparedLimits limits;
    // The drawing thread asks for states, so it must not wait for a file. Take file_lock first.
    std::mutex file_lock;
    mutable std::mutex lock;
    std::filesystem::path index_path, data_path;
    std::unique_ptr<FILE, Close> data;
    std::map<StageDigest, Known> stages;
    std::atomic<size_t> ready_stages{};
    uint32_t end{};
    // Whether something did not fit, and whether the next preparation starts over.
    bool refused{}, start_over{};
    bool finished{};
    void load();
    std::optional<Stage> find(const StageDigest &digest) const;
    // Fills out with the unpacked part, unless it is damaged.
    template<class T>
    bool read(const Part &part, std::vector<T> &out);
    void forget(const StageDigest &digest);
};

struct PrepareResult {
    uint64_t done{}, total{}, failed{}, compiled{};
    // Stages left to the title because of max_prepared_words or max_prepared_driver.
    uint64_t too_large{};
    // Capture kernels added to the title's archive.
    uint64_t kernels{};
    // The set reached its size limit, so draws compile what was not in it. All items count as done all the same.
    bool full{};
    bool complete{}, saved{};
    std::map<std::string, uint64_t> errors;
};
// Compiles what draws with these shaders are expected to need, and saves it for the title's later runs. Work that
// an earlier call saved is not repeated. The driver cannot be interrupted: when a worker is still in it two seconds
// after cancel, the finished work is saved and leave is called, which must end the process.
PrepareResult prepare_shaders(Device &, uint64_t title, const ShaderFiles &, unsigned workers,
                              const std::atomic<bool> &cancel, const ShaderProgress &progress,
                              const std::function<void(const PrepareResult &)> &leave, PreparedLimits limits = {});
}
