#include "gx2_vk_prepared.h"
#include "platform.h"
#include <cstring>
#include <fstream>
#include <unistd.h>
#include <zlib.h>

namespace gx2::vk {
namespace {
constexpr uint32_t magic = 0x47585334; // GXS4 notes when to start over
struct Header {
    // Of the fields below.
    StageDigest digest;
    uint32_t magic, abi, complete, start_over, count;
    StageDigest table;
};
struct Entry {
    StageDigest digest;
    PreparedShaders::Stage stage;
};

template<class T>
std::span<const uint32_t> words_of(const T *data, size_t count) {
    static_assert(sizeof(T) % 4 == 0 && alignof(T) == 4);
    return {reinterpret_cast<const uint32_t *>(data), count * (sizeof(T) / 4)};
}
StageDigest header_digest(const Header &header) { return hash_spirv_words(words_of(&header, 1).subspan(8)); }

std::vector<uint32_t> pack(std::span<const std::byte> from) {
    uLongf size = compressBound(from.size());
    std::vector<uint32_t> packed((size + 3) / 4);
    if (compress2(reinterpret_cast<Bytef *>(packed.data()), &size, reinterpret_cast<const Bytef *>(from.data()),
                  from.size(), 1) != Z_OK)
        throw std::runtime_error("compressing a prepared stage failed");
    packed.resize((size + 3) / 4);
    return packed;
}
}

void PreparedShaders::load() {
    stages.clear();
    ready_stages.store(0, std::memory_order_relaxed);
    end = 0;
    finished = start_over = false;
    std::ifstream file(index_path, std::ios::binary);
    Header header;
    if (!data || !file.read(reinterpret_cast<char *>(&header), sizeof(header)) ||
        header.digest != header_digest(header) || header.magic != magic || header.abi != abi::kShaderAbiVersion ||
        header.count > limits.stages)
        return;
    std::error_code error;
    if (std::filesystem::file_size(index_path, error) != sizeof(header) + header.count * uint64_t(sizeof(Entry)) ||
        error)
        return;
    std::vector<Entry> table(header.count);
    if (!file.read(reinterpret_cast<char *>(table.data()), std::streamsize(table.size() * sizeof(Entry))) ||
        hash_spirv_words(words_of(table.data(), table.size())) != header.table)
        return;
    // After the index, because the data it names was there first.
    const auto data_size = std::filesystem::file_size(data_path, error);
    if (error) return;
    const auto valid = [&](const Part &part, size_t max_size) {
        // Deflate cannot expand data by more than 1032, and what it cannot compress hardly grows.
        return part.offset % 4 == 0 && part.packed % 4 == 0 && part.packed && part.size && part.size <= max_size &&
               part.size / 1032 <= part.packed && part.packed <= 2 * uint64_t(part.size) + 64 &&
               uint64_t(part.offset) + part.packed <= std::min<uint64_t>(data_size, limits.bytes);
    };
    size_t ready = 0;
    for (const auto &[digest, stage] : table) {
        if (stage.state == State::Ready) {
            if (!valid(stage.spirv, max_prepared_words * 4) || !valid(stage.driver, max_prepared_driver) ||
                stage.spirv.size % 4)
                continue;
            end = std::max({end, stage.spirv.offset + stage.spirv.packed, stage.driver.offset + stage.driver.packed});
        }
        if (stages.emplace(digest, Known{stage}).second && stage.state == State::Ready) ++ready;
    }
    ready_stages.store(ready, std::memory_order_relaxed);
    finished = header.complete;
    start_over = header.start_over;
}

PreparedShaders::PreparedShaders(const std::filesystem::path &archive, PreparedLimits limits)
    : limits(limits), index_path(archive), data_path(archive) {
    index_path.replace_extension(".shaders");
    data_path.replace_extension(".shaderdata");
    data.reset(fopen(data_path.string().c_str(), "rb"));
    load();
}

void PreparedShaders::open_for_writing() {
    std::filesystem::create_directories(data_path.parent_path());
    const auto name = data_path.string();
    // Creates it without truncating a set that another process writes.
    std::unique_ptr<FILE, Close> file(fopen(name.c_str(), "ab"));
    if (file) file.reset(fopen(name.c_str(), "r+b"));
    if (!file) throw std::runtime_error("cannot write " + name);
    if (const auto failed = platform::lock_file(fileno(file.get())))
        throw std::runtime_error(failed == std::errc::operation_would_block
                                     ? "the title's shaders are already being prepared"
                                     : "cannot lock " + name + ": " + failed.message());
    // A failed write shows in add, and the index never refers to data that is still in a buffer.
    setvbuf(file.get(), nullptr, _IONBF, 0);
    bool empty;
    {
        std::scoped_lock guard(file_lock, lock);
        data = std::move(file);
        // Another process may have written since the constructor.
        load();
        empty = std::exchange(start_over, false);
        if (empty) {
            stages.clear();
            ready_stages.store(0, std::memory_order_relaxed);
            end = 0;
            finished = false;
        }
    }
    if (empty && !save(false)) throw std::runtime_error("cannot write " + index_path.string());
}

PreparedShaders::State PreparedShaders::state(const StageDigest &digest) const {
    std::lock_guard guard(lock);
    const auto it = stages.find(digest);
    return it == stages.end() ? State::Missing : it->second.stage.state;
}

std::optional<PreparedShaders::Stage> PreparedShaders::find(const StageDigest &digest) const {
    std::lock_guard guard(lock);
    const auto it = stages.find(digest);
    return it == stages.end() || it->second.stage.state != State::Ready ? std::nullopt
                                                                        : std::optional(it->second.stage);
}

template<class T>
bool PreparedShaders::read(const Part &part, std::vector<T> &out) {
    std::vector<uint32_t> packed(part.packed / 4);
    {
        std::lock_guard guard(file_lock);
        if (fseek(data.get(), long(part.offset), SEEK_SET) != 0 ||
            fread(packed.data(), 4, packed.size(), data.get()) != packed.size())
            return false;
    }
    if (hash_spirv_words(packed) != part.check) return false;
    out.resize(part.size / sizeof(T));
    uLongf size = part.size;
    return uncompress(reinterpret_cast<Bytef *>(out.data()), &size, reinterpret_cast<const Bytef *>(packed.data()),
                      part.packed) == Z_OK &&
           size == part.size;
}

void PreparedShaders::forget(const StageDigest &digest) {
    std::lock_guard guard(lock);
    if (const auto it = stages.find(digest); it != stages.end()) {
        if (it->second.stage.state == State::Ready) ready_stages.fetch_sub(1, std::memory_order_relaxed);
        stages.erase(it);
    }
}

bool PreparedShaders::checked(const StageDigest &digest) const {
    std::lock_guard guard(lock);
    const auto it = stages.find(digest);
    return it != stages.end() && it->second.stage.state == State::Ready && it->second.used;
}

bool PreparedShaders::intact(const StageDigest &digest) {
    return checked(digest) || (!spirv(digest).empty() && !driver(digest).empty());
}

std::vector<uint32_t> PreparedShaders::spirv(const StageDigest &digest) {
    const auto stage = find(digest);
    std::vector<uint32_t> out;
    if (!stage || read(stage->spirv, out)) return out;
    forget(digest);
    return {};
}

std::vector<std::byte> PreparedShaders::driver(const StageDigest &digest) {
    const auto stage = find(digest);
    std::vector<std::byte> out;
    if (!stage) return out;
    if (!read(stage->driver, out)) {
        forget(digest);
        return {};
    }
    std::lock_guard guard(lock);
    if (const auto it = stages.find(digest); it != stages.end()) it->second.used = true;
    return out;
}

bool PreparedShaders::add(const StageDigest &digest, std::span<const uint32_t> spirv,
                          std::span<const std::byte> driver) {
    const auto spirv_words = pack(std::as_bytes(spirv)), driver_words = pack(driver);
    const auto part = [](const std::vector<uint32_t> &packed, size_t size) {
        return Part{hash_spirv_words(packed), 0, uint32_t(packed.size() * 4), uint32_t(size)};
    };
    Stage stage{State::Ready, part(spirv_words, spirv.size_bytes()), part(driver_words, driver.size())};
    std::lock_guard file_guard(file_lock);
    {
        std::lock_guard guard(lock);
        if (end + size_t(stage.spirv.packed) + stage.driver.packed > limits.bytes ||
            (stages.size() >= limits.stages && !stages.contains(digest))) {
            refused = true;
            return false;
        }
    }
    stage.spirv.offset = end;
    stage.driver.offset = end + stage.spirv.packed;
    if (fseek(data.get(), long(end), SEEK_SET) != 0) throw std::runtime_error("writing a prepared stage failed");
    for (const auto *words : {&spirv_words, &driver_words})
        if (fwrite(words->data(), 4, words->size(), data.get()) != words->size())
            throw std::runtime_error("writing a prepared stage failed");
    end = stage.driver.offset + stage.driver.packed;
    std::lock_guard guard(lock);
    const auto it = stages.find(digest);
    const bool was_ready = it != stages.end() && it->second.stage.state == State::Ready;
    stages.insert_or_assign(digest, Known{stage, true});
    if (!was_ready) ready_stages.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void PreparedShaders::skip(const StageDigest &digest, State reason) {
    // Not while add writes the data of a stage that it has found room for.
    std::scoped_lock guard(file_lock, lock);
    const auto it = stages.find(digest);
    if (stages.size() < limits.stages || it != stages.end()) {
        const bool was_ready = it != stages.end() && it->second.stage.state == State::Ready;
        stages.insert_or_assign(digest, Known{{reason, {}, {}}, true});
        if (was_ready && reason != State::Ready) ready_stages.fetch_sub(1, std::memory_order_relaxed);
        else if (!was_ready && reason == State::Ready) ready_stages.fetch_add(1, std::memory_order_relaxed);
    } else {
        refused = true;
    }
}

bool PreparedShaders::save(bool complete) {
    std::vector<Entry> table;
    bool next_starts_over;
    {
        std::scoped_lock guard(file_lock, lock);
        size_t unused = 0;
        for (const auto &[digest, known] : stages) {
            table.push_back({digest, known.stage});
            unused += !known.used;
        }
        // The workers do not reach a limit at the same stage every time, so a few unused ones say nothing.
        next_starts_over = complete && (refused || stages.size() >= limits.stages || end >= limits.bytes) &&
                           unused > stages.size() / 8;
    }
    // Otherwise a power loss could leave an index that names data which was never written.
    if (fsync(fileno(data.get())) != 0) return false;
    Header header{{},
                  magic,
                  abi::kShaderAbiVersion,
                  complete,
                  next_starts_over,
                  uint32_t(table.size()),
                  hash_spirv_words(words_of(table.data(), table.size()))};
    header.digest = header_digest(header);
    std::string name = index_path.string() + ".XXXXXX";
    const int fd = mkstemp(name.data());
    if (fd < 0) return false;
    auto *file = fdopen(fd, "wb");
    if (!file) close(fd);
    bool good = file && fwrite(&header, sizeof(header), 1, file) == 1 &&
                fwrite(table.data(), sizeof(Entry), table.size(), file) == table.size();
    if (file) good = fclose(file) == 0 && good;
    if (good && platform::replace_file(name.c_str(), index_path.string().c_str())) return true;
    std::remove(name.c_str());
    return false;
}
}
