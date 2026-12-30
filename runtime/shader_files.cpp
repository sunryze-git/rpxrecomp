#include "shader_files.h"
#include "host_cores.h"
#include <algorithm>
#include <cstring>
#include <exception>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <system_error>
#include <thread>

namespace gx2 {
namespace {
using Bytes = std::span<const uint8_t>;
constexpr size_t max_code = 1u << 18;
constexpr unsigned max_depth = 6;

// Reads outside the data give 0 and slices outside it are empty.
uint32_t le32(Bytes b, size_t at) {
    if (at > b.size() || b.size() - at < 4) return 0;
    return b[at] | b[at + 1] << 8 | b[at + 2] << 16 | uint32_t(b[at + 3]) << 24;
}
uint32_t be32(Bytes b, size_t at) { return __builtin_bswap32(le32(b, at)); }
uint32_t be16(Bytes b, size_t at) { return at < b.size() && b.size() - at >= 2 ? b[at] << 8 | b[at + 1] : 0; }
Bytes slice(Bytes b, size_t at, size_t size) {
    return at <= b.size() && size <= b.size() - at ? b.subspan(at, size) : Bytes{};
}
bool magic(Bytes b, size_t at, const char *text) {
    const auto s = slice(b, at, 4);
    return !s.empty() && !std::memcmp(s.data(), text, 4);
}
// base + a signed offset, or nothing if that leaves the data.
std::optional<size_t> relative(Bytes b, size_t base, uint32_t offset) {
    const int64_t at = int64_t(base) + int32_t(offset);
    if (!offset || at <= 0 || uint64_t(at) >= b.size()) return std::nullopt;
    return size_t(at);
}

template<class Word>
std::array<uint32_t, 52> vertex_regs(Word word) {
    std::array<uint32_t, 52> r{};
    for (uint32_t i = 0; i < std::min(word(3), 10u); ++i) r[4 + i] = word(4 + i);
    r[14] = word(14);
    std::fill_n(r.begin() + 17, 32, 255u);
    for (uint32_t i = 0; i < std::min(word(16), 32u); ++i) {
        r[17 + i] = word(17 + i) & 255;
        if (r[17 + i] != 255) r[16] = i + 1;
    }
    return r;
}
template<class Word>
std::array<uint32_t, 52> pixel_regs(Word word) {
    std::array<uint32_t, 52> r{};
    r[2] = word(2);
    r[3] = word(3);
    r[4] = r[2] & 63;
    for (uint32_t i = 0; i < std::min(word(4), 32u); ++i) r[5 + i] = word(5 + i);
    return r;
}
// The same words from a list of SET_CONTEXT_REG packets.
std::array<uint32_t, 52> packet_regs(Bytes packets, bool vertex) {
    std::map<uint32_t, uint32_t> set;
    for (size_t at = 0; packets.size() - at >= 8;) {
        const uint32_t header = be32(packets, at), count = header >> 16 & 0x3fff, first = be32(packets, at + 4);
        if (header >> 30 != 3 || (header >> 8 & 255) != 0x69 || first > 0x1000) break;
        const auto values = slice(packets, at + 8, size_t(count) * 4);
        if (values.empty()) break;
        for (uint32_t i = 0; i < count; ++i) set[first + i] = be32(values, i * 4);
        at += 8 + values.size();
    }
    const auto reg = [&](uint32_t index, uint32_t missing = 0) {
        auto it = set.find(index);
        return it == set.end() ? missing : it->second;
    };
    if (vertex)
        return vertex_regs([&](uint32_t i) {
            return i == 3    ? 10u
                   : i == 14 ? reg(0x207)
                   : i == 16 ? 32u
                   : i >= 17 ? reg(0xe0 + i - 17, 255)
                             : reg(0x185 + i - 4);
        });
    return pixel_regs([&](uint32_t i) {
        return i == 2 ? reg(0x1b3) : i == 3 ? reg(0x1b4) : i == 4 ? 32u : reg(0x191 + i - 5);
    });
}

struct Cancelled {};
struct OverBudget {};
struct Damaged {};

// The memory all workers may use for file contents.
class Budget {
    std::atomic<size_t> used{};

public:
    const size_t limit;
    explicit Budget(size_t limit) : limit(limit) {}
    void take(size_t size) {
        size_t now = used;
        do {
            if (size > limit - now) throw OverBudget{};
        } while (!used.compare_exchange_weak(now, now + size));
    }
    void give(size_t size) { used -= size; }
};
struct Buffer {
    Budget &budget;
    const size_t size;
    std::vector<uint8_t> data;
    Buffer(Budget &budget, size_t size) : budget(budget), size(size) { budget.take(size); }
    ~Buffer() {
        data = {};
        budget.give(size);
    }
    Buffer(const Buffer &) = delete;
};

// The shaders all workers found.
class Found {
    std::mutex lock;
    std::map<StoredShader, uint32_t> shaders[2];
    std::set<std::pair<uint32_t, uint32_t>> pairs;
    size_t code_bytes{};
    uint64_t dropped{};

public:
    static constexpr uint32_t none = UINT32_MAX;
    uint32_t add(bool vertex, Bytes code, const std::array<uint32_t, 52> &regs) {
        if (code.empty() || code.size() % 8 || code.size() > max_code) return none;
        StoredShader shader{std::string(reinterpret_cast<const char *>(code.data()), code.size()), regs};
        std::lock_guard guard(lock);
        auto &seen = shaders[!vertex];
        if (auto it = seen.find(shader); it != seen.end()) return it->second;
        if (seen.size() >= ShaderFiles::max_shaders || code.size() > ShaderFiles::max_code - code_bytes) {
            ++dropped;
            return none;
        }
        code_bytes += code.size();
        return seen.emplace(std::move(shader), uint32_t(seen.size())).first->second;
    }
    void pair(uint32_t vertex, uint32_t pixel) {
        if (vertex == none || pixel == none) return;
        std::lock_guard guard(lock);
        if (pairs.size() < ShaderFiles::max_pairs) pairs.emplace(vertex, pixel);
        else dropped += !pairs.contains({vertex, pixel});
    }
    // Moves everything out, in an order that does not depend on which worker came first.
    void take(ShaderFiles &out) {
        std::vector<uint32_t> order[2];
        for (int k = 0; k < 2; ++k) {
            auto &list = k ? out.pixel : out.vertex;
            order[k].resize(shaders[k].size());
            list.reserve(shaders[k].size());
            while (!shaders[k].empty()) {
                auto node = shaders[k].extract(shaders[k].begin());
                order[k][node.mapped()] = uint32_t(list.size());
                list.push_back(std::move(node.key()));
            }
        }
        for (const auto &[v, p] : pairs) out.pairs.emplace_back(order[0][v], order[1][p]);
        std::ranges::sort(out.pairs);
        out.dropped = dropped;
    }
};

// Finds the shaders in one file.
class Reader {
    Found &found;
    Budget &budget;
    const std::atomic<bool> &cancel;
    size_t work{};

public:
    bool damaged{}, any{};
    Reader(Found &found, Budget &budget, const std::atomic<bool> &cancel)
        : found(found), budget(budget), cancel(cancel) {}

    void read(Bytes data, unsigned depth = 0) {
        spend(1);
        if (depth > max_depth) {
            damaged = true;
            return;
        }
        if (magic(data, 0, "Yaz0")) return yaz0(data, depth);
        if (magic(data, 0, "SARC") && be16(data, 6) == 0xfeff) return sarc(data, depth);
        if (magic(data, 0, "BAHS")) {
            bahs(data);
            return;
        }
        const bool effects = magic(data, 0, "EFTB");
        spend(data.size());
        for (size_t at = 0; data.size() >= 32 && at <= data.size() - 32; at += 4) {
            if (cancel) throw Cancelled{};
            if (magic(data, at, "Gfx2")) at = gfx2(data, at, effects) - 4;
            else if (magic(data, at, "FSHA")) {
                const auto file = slice(data, at, be32(data, at + 12));
                if (file.size() > 32) {
                    fsha(file);
                    at += (file.size() & ~size_t(3)) - 4;
                }
            } else if (at && magic(data, at, "Yaz0") && !be32(data, at + 8)) {
                // Its packed size is not stored, so the scan goes on behind the magic.
                read(data.subspan(at), depth + 1);
            } else if (at && magic(data, at, "BAHS")) {
                const auto file = slice(data, at, le32(data, at + 8));
                if (file.size() > 32) {
                    bahs(file);
                    at += (file.size() & ~size_t(3)) - 4;
                }
            }
        }
    }

private:
    uint32_t add(bool vertex, Bytes code, const std::array<uint32_t, 52> &regs) {
        const auto index = found.add(vertex, code, regs);
        any |= index != Found::none;
        return index;
    }
    // Containers can name the same bytes many times over, so the reading of a file ends somewhere.
    void spend(size_t bytes) {
        if (cancel) throw Cancelled{};
        work += bytes;
        if (work > 4 * budget.limit) throw Damaged{};
    }
    void yaz0(Bytes in, unsigned depth) {
        const size_t size = be32(in, 4);
        // A code byte and eight three-byte copies of 273 bytes are the densest input.
        if (size / 88 > in.size()) {
            damaged = true;
            return;
        }
        spend(size);
        Buffer buffer(budget, size);
        auto &data = buffer.data;
        data.reserve(size);
        size_t at = 16;
        for (unsigned code = 0, bits = 0; data.size() < size; code <<= 1, --bits) {
            if (!bits) {
                if (cancel) throw Cancelled{};
                if (at >= in.size()) break;
                code = in[at++];
                bits = 8;
            }
            if (code & 0x80) {
                if (at >= in.size()) break;
                data.push_back(in[at++]);
                continue;
            }
            const auto ref = slice(in, at, 2);
            if (ref.empty()) break;
            at += 2;
            const size_t distance = ((ref[0] & 15) << 8 | ref[1]) + 1;
            size_t count = ref[0] >> 4;
            if (count) count += 2;
            else if (at < in.size()) count = in[at++] + 0x12;
            else break;
            if (distance > data.size()) break;
            for (count = std::min(count, size - data.size()); count; --count)
                data.push_back(data[data.size() - distance]);
        }
        if (data.size() != size) {
            damaged = true;
            return;
        }
        read(data, depth + 1);
    }
    void sarc(Bytes in, unsigned depth) {
        const size_t table = be16(in, 4), base = be32(in, 12);
        if (!magic(in, table, "SFAT")) {
            damaged = true;
            return;
        }
        for (uint32_t i = 0, count = be16(in, table + 6); i < count; ++i) {
            const size_t node = table + 12 + i * size_t(16);
            const uint32_t begin = be32(in, node + 8), end = be32(in, node + 12);
            const auto file = end >= begin ? slice(in, base + size_t(begin), end - begin) : Bytes{};
            if (!file.empty()) read(file, depth + 1);
            else damaged |= begin != end;
        }
    }
    // Returns where the blocks end.
    size_t gfx2(Bytes in, size_t start, bool effects) {
        std::vector<uint32_t> shaders[2];
        std::array<uint32_t, 52> regs{};
        size_t at = start + std::max(be32(in, start + 4), 32u);
        while (magic(in, at, "BLK{")) {
            const uint32_t header = be32(in, at + 4), type = be32(in, at + 16), size = be32(in, at + 20);
            const auto body = slice(in, at + header, size);
            if (header < 32 || (size && body.empty())) {
                damaged = true;
                break;
            }
            at += header + body.size();
            if (type == 1) break;
            const auto word = [&](uint32_t i) { return be32(body, i * 4); };
            if (type == 3) regs = vertex_regs(word);
            else if (type == 6) regs = pixel_regs(word);
            else if (type == 5 || type == 7) shaders[type == 7].push_back(add(type == 5, body, regs));
        }
        const auto &[vertex, pixel] = shaders;
        const auto use = [&](size_t v, size_t p) {
            if (v < vertex.size() && p < pixel.size()) found.pair(vertex[v], pixel[p]);
        };
        if (effects) {
            // An effect's emitters each name up to three vertex and pixel shaders by index.
            spend(start);
            for (size_t e = 0; e < start; e += 4)
                if (magic(in, e, "EMTR"))
                    for (size_t k = 0, names = e + be32(in, e + 20) + 2252; k < 3; ++k, names += 8)
                        if (names + 8 <= start) use(be32(in, names), be32(in, names + 4));
        } else
            for (size_t i = 0; i < vertex.size(); ++i) use(i, i);
        return std::max(at & ~size_t(3), start + 32);
    }
    void bahs(Bytes in) {
        const size_t list = 24 + size_t(le32(in, 20));
        size_t at = list + 8;
        uint32_t last = Found::none;
        for (uint32_t i = 0, count = le32(in, list + 4); i < count; ++i) {
            const uint32_t size = le32(in, at), type = le32(in, at + 4);
            const auto body = slice(in, at + 16, le32(in, at + 12));
            if (size < 16 || body.empty()) {
                damaged = true;
                break;
            }
            at += size;
            if (type > 1) continue;
            const auto word = [&](uint32_t k) { return le32(body, k * 4); };
            const uint32_t field = type ? 41 : 52;
            const auto code = slice(body, word(field + 1), word(field));
            if (type) found.pair(last, add(false, code, pixel_regs(word)));
            else last = add(true, code, vertex_regs(word));
        }
    }
    // A program holds self-relative pointers to a vertex and a pixel shader header, which programs share.
    void fsha(Bytes in) {
        const bool old = be32(in, 4) < 0x03050000;
        const auto shader = [&](size_t at, bool vertex) {
            const auto word = [&](uint32_t k) { return be32(in, at + k * 4); };
            if (old) {
                const uint32_t field = vertex ? 52 : 41;
                if (vertex ? word(50) != 14 || word(51) != 16 || word(3) > 10 || word(16) > 32
                           : word(4) > 32 || (word(2) & 63) != word(4) || word(36))
                    return Found::none;
                const auto code = relative(in, at + field * 4 + 4, word(field + 1));
                return code ? add(vertex, slice(in, *code, word(field)), vertex ? vertex_regs(word) : pixel_regs(word))
                            : Found::none;
            }
            if (word(0) != (vertex ? 0x02010000u : 0x05010000u) || word(1) || word(3) > 0x600) return Found::none;
            const auto code = relative(in, at + 16, word(4)), packets = relative(in, at + 20, word(5));
            if (!code || !packets || be32(in, *packets) >> 24 != 0xc0) return Found::none;
            const auto list = slice(in, *packets, word(3));
            spend(list.size());
            return list.empty() ? Found::none : add(vertex, slice(in, *code, word(2)), packet_regs(list, vertex));
        };
        // By offset. The input decides how many there are, so only valid ones count and their number is limited.
        std::map<size_t, uint32_t> vertex, pixel;
        const auto keep = [&](std::map<size_t, uint32_t> &known, size_t at, uint32_t index) {
            if (known.size() >= ShaderFiles::max_shaders) throw Damaged{};
            known.emplace(at, index);
        };
        for (size_t at = 0; at + 24 <= in.size(); at += 4) {
            if (cancel) throw Cancelled{};
            if (const auto index = shader(at, true); index != Found::none) keep(vertex, at, index);
        }
        for (size_t at = 0; !vertex.empty() && at + 16 <= in.size(); at += 4) {
            if (cancel) throw Cancelled{};
            const auto header = relative(in, at, be32(in, at));
            const auto known = header ? vertex.find(*header) : vertex.end();
            if (known == vertex.end()) continue;
            const size_t field = at + (old ? 8 : 12);
            const auto other = relative(in, field, be32(in, field));
            if (!other) continue;
            const auto seen = pixel.find(*other);
            const auto index = seen == pixel.end() ? shader(*other, false) : seen->second;
            if (index == Found::none) continue;
            if (seen == pixel.end()) keep(pixel, *other, index);
            found.pair(known->second, index);
        }
    }
};

// Runs step on this thread and up to workers-1 others, each until it returns false. An exception stops them
// all, and the first one is thrown here once they have ended.
template<class Step>
void run_workers(unsigned workers, const Step &step) {
    std::atomic<bool> failed{};
    std::exception_ptr error;
    const auto work = [&] {
        host_cores::use_all();
        try {
            while (!failed && step()) {}
        } catch (...) {
            if (!failed.exchange(true)) error = std::current_exception();
        }
    };
    {
        std::vector<std::jthread> threads;
        threads.reserve(workers);
        // When the system refuses another thread, those that run do its work.
        try {
            while (threads.size() + 1 < workers) threads.emplace_back(work);
        } catch (const std::system_error &) {}
        work();
    }
    if (error) std::rethrow_exception(error);
}
}

ShaderFiles read_shader_files(const std::vector<std::filesystem::path> &directories, unsigned workers,
                              const std::atomic<bool> &cancel, const ShaderProgress &progress, size_t memory) {
    namespace fs = std::filesystem;
    ShaderFiles out;
    std::vector<fs::path> paths, open = directories;
    while (!open.empty() && !cancel) {
        const auto directory = std::move(open.back());
        open.pop_back();
        std::error_code error;
        for (fs::directory_iterator it(directory, error), end; !error && it != end; it.increment(error)) {
            std::error_code unknown;
            const auto type = it->symlink_status(unknown).type();
            if (unknown) ++out.unreadable;
            else if (type == fs::file_type::directory) open.push_back(it->path());
            else if (type == fs::file_type::regular) paths.push_back(it->path());
        }
        out.unreadable += error && error != std::errc::no_such_file_or_directory;
    }
    Budget budget(memory);
    Found found;
    std::atomic<size_t> next{};
    std::mutex lock;
    std::vector<size_t> large;
    const auto read = [&](size_t index, bool alone) {
        bool unreadable = false, damaged = false, any = false;
        try {
            const auto size = fs::file_size(paths[index]);
            Buffer file(budget, size);
            file.data.resize(size);
            std::ifstream in(paths[index], std::ios::binary);
            constexpr size_t part = size_t(16) << 20;
            for (size_t at = 0; at < size && in; at += part) {
                if (cancel) throw Cancelled{};
                in.read(reinterpret_cast<char *>(file.data.data() + at), std::streamsize(std::min(part, size - at)));
            }
            unreadable = !in;
            if (!unreadable) {
                Reader reader(found, budget, cancel);
                try {
                    reader.read(file.data);
                } catch (const Damaged &) {
                    reader.damaged = true;
                }
                damaged = reader.damaged;
                any = reader.any;
            }
        } catch (const Cancelled &) {
            return;
        } catch (const OverBudget &) {
            if (!alone) {
                std::lock_guard guard(lock);
                large.push_back(index);
                return;
            }
            unreadable = true;
        } catch (const std::exception &) {
            unreadable = true;
        }
        std::lock_guard guard(lock);
        ++out.files;
        out.unreadable += unreadable;
        out.damaged += damaged;
        out.without_shaders += !any;
        if (progress) progress(out.files, paths.size());
    };
    run_workers(workers, [&] {
        const size_t i = next++;
        if (cancel || i >= paths.size()) return false;
        read(i, false);
        return true;
    });
    // Files the others left no memory for. What was found in them before counts once.
    for (const auto index : large)
        if (!cancel) read(index, true);
    found.take(out);
    return out;
}
}
