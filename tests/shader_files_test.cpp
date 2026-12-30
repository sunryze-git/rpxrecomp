// The reader of shaders in a title's files, on synthetic containers and on damaged copies of them.
#undef NDEBUG
#include "../runtime/shader_files.h"
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <malloc.h>
#include <thread>
#include <unistd.h>
namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;
using gx2::ShaderFiles;

// Heap use, for the limit that holds while a file is read.
static std::atomic<size_t> live, peak;
void *operator new(size_t size) {
    void *p = std::malloc(size);
    if (!p) throw std::bad_alloc();
    const size_t now = live += malloc_usable_size(p);
    for (size_t old = peak; now > old && !peak.compare_exchange_weak(old, now);) {}
    return p;
}
void operator delete(void *p) noexcept {
    live -= malloc_usable_size(p);
    std::free(p);
}
void operator delete(void *p, size_t) noexcept { operator delete(p); }

static void put(Bytes &out, uint32_t value) {
    for (int s = 24; s >= 0; s -= 8) out.push_back(uint8_t(value >> s));
}
static void put_le(Bytes &out, uint32_t value) { put(out, __builtin_bswap32(value)); }
static void text(Bytes &out, const char *s) { out.insert(out.end(), s, s + 4); }
static void set(Bytes &out, size_t at, uint32_t value) {
    Bytes b;
    put(b, value);
    std::copy(b.begin(), b.end(), out.begin() + at);
}
static void append(Bytes &out, const Bytes &more) { out.insert(out.end(), more.begin(), more.end()); }

static Bytes code(uint8_t fill) { return Bytes(16, fill); }
static std::vector<uint32_t> vertex_words() {
    std::vector<uint32_t> w(54, 0);
    w[3] = 1;
    w[4] = 0xffffff00;
    w[14] = 7;
    w[16] = 2;
    w[17] = 5;
    w[18] = 255;
    w[50] = 14;
    w[51] = 16;
    w[52] = 16;
    return w;
}
static std::vector<uint32_t> pixel_words() {
    std::vector<uint32_t> w(43, 0);
    w[2] = 0x14000001;
    w[4] = 1;
    w[5] = 0x100;
    w[41] = 16;
    return w;
}
static Bytes gfx2(int vertex, int pixel) {
    Bytes out;
    text(out, "Gfx2");
    put(out, 32);
    out.resize(32);
    auto block = [&](uint32_t type, const Bytes &body) {
        text(out, "BLK{");
        for (uint32_t v : {32u, 1u, 0u, type, uint32_t(body.size()), 0u, 0u}) put(out, v);
        append(out, body);
    };
    auto words = [](const std::vector<uint32_t> &w) {
        Bytes b;
        for (auto v : w) put(b, v);
        return b;
    };
    for (int i = 0; i < vertex; ++i) {
        block(3, words(vertex_words()));
        block(5, code(uint8_t(1 + i)));
    }
    for (int i = 0; i < pixel; ++i) {
        block(6, words(pixel_words()));
        block(7, code(uint8_t(101 + i)));
    }
    block(1, {});
    return out;
}
static Bytes bahs() {
    Bytes out;
    text(out, "BAHS");
    for (uint32_t v : {0u, 0u, 0u, 0u, 0u}) put_le(out, v);
    put_le(out, 0);
    put_le(out, 2);
    auto entry = [&](uint32_t type, std::vector<uint32_t> w, const Bytes &body) {
        w.back() = uint32_t(w.size() * 4);
        put_le(out, uint32_t(16 + w.size() * 4 + body.size()));
        put_le(out, type);
        put_le(out, 0);
        put_le(out, uint32_t(w.size() * 4 + body.size()));
        for (auto v : w) put_le(out, v);
        append(out, body);
    };
    entry(0, vertex_words(), code(1));
    entry(1, pixel_words(), code(101));
    Bytes size;
    put_le(size, uint32_t(out.size()));
    std::copy(size.begin(), size.end(), out.begin() + 8);
    return out;
}
// Shaders with a program that points to both: headers with register words, or with register packets.
static Bytes fsha(bool old) {
    Bytes out;
    text(out, "FSHA");
    put(out, old ? 0x03040000 : 0x03050000);
    put(out, 0);
    put(out, 0);
    size_t header[2];
    for (int pixel = 0; pixel < 2; ++pixel) {
        header[pixel] = out.size();
        const auto body = code(pixel ? 101 : 1);
        const auto words = pixel ? pixel_words() : vertex_words();
        if (old) {
            for (auto v : words) put(out, v);
            set(out, out.size() - 4, 4);
            append(out, body);
            continue;
        }
        Bytes packets;
        auto regs = [&](uint32_t first, std::vector<uint32_t> values) {
            put(packets, 0xc0006900u | uint32_t(values.size()) << 16);
            put(packets, first);
            for (auto v : values) put(packets, v);
        };
        if (pixel) {
            regs(0x1b3, {words[2], words[3]});
            regs(0x191, {words[5]});
        } else {
            regs(0x185, {words[4]});
            regs(0xe0, {words[17], words[18]});
            regs(0x207, {words[14]});
        }
        put(out, pixel ? 0x05010000 : 0x02010000);
        put(out, 0);
        put(out, 16);
        put(out, uint32_t(packets.size()));
        put(out, 8);
        put(out, 4 + 16);
        append(out, body);
        append(out, packets);
    }
    const size_t program = out.size(), second = program + (old ? 8 : 12);
    out.resize(second + 8);
    set(out, program, uint32_t(header[0] - program));
    set(out, second, uint32_t(header[1] - second));
    set(out, 12, uint32_t(out.size()));
    return out;
}
// A program archive with count more headers of one kind. They share their code, or each has its own. When they are for
// pixel shaders, programs refer to each. Without valid ones the programs refer to as many places that hold no header.
static Bytes many_headers(bool old, bool pixel, size_t count, bool valid = true, bool own = false) {
    Bytes out = fsha(old);
    const auto word = [&](size_t at) {
        uint32_t v;
        std::memcpy(&v, out.data() + at, 4);
        return __builtin_bswap32(v);
    };
    const size_t vertex = 16, length = !old ? 24 : pixel ? 43 * 4 : 54 * 4;
    const size_t first = !pixel ? vertex : vertex + (old ? 54 * 4 + 16 : 24 + 16 + word(vertex + 12));
    const Bytes header(out.begin() + first, out.begin() + first + length);
    const size_t headers = out.size();
    const size_t stride = length + (own ? 16 : 0);
    out.reserve(headers + count * (stride + 8));
    for (size_t i = 0; i < count; ++i) {
        const size_t at = out.size();
        append(out, header);
        // Offsets are relative to where they are.
        for (const size_t field : old ? std::vector{length - 4} : std::vector{size_t(16), size_t(20)})
            set(out, at + field, word(first + field) + uint32_t(first - at));
        if (!valid) set(out, at, 0);
        if (!own) continue;
        const size_t field = old ? length - 4 : 16;
        set(out, at + field, uint32_t(length - field));
        for (size_t k = 0; k < 4; ++k) put(out, uint32_t(i));
    }
    // A program points to the vertex shader and, a few words later, to the pixel shader, so neighbours can interlock.
    const size_t step = old ? 2 : 3;
    for (size_t i = 0; pixel && i + step <= count; i += step) {
        for (size_t k = 0; k < step; ++k) put(out, uint32_t(vertex - out.size()));
        for (size_t k = 0; k < step; ++k) put(out, uint32_t(headers + (i + k) * stride - out.size()));
    }
    // Programs are longer than what is written here.
    out.resize(out.size() + 16);
    set(out, 12, uint32_t(out.size()));
    return out;
}
static Bytes yaz0(const Bytes &data) {
    Bytes out;
    text(out, "Yaz0");
    put(out, uint32_t(data.size()));
    put(out, 0);
    put(out, 0);
    for (size_t i = 0; i < data.size(); ++i) {
        if (i % 8 == 0) out.push_back(0xff);
        out.push_back(data[i]);
    }
    return out;
}
static Bytes sarc(const std::vector<Bytes> &files) {
    const uint32_t base = uint32_t(20 + 12 + files.size() * 16);
    Bytes out, data;
    text(out, "SARC");
    put(out, 20u << 16 | 0xfeff);
    put(out, 0);
    put(out, base);
    put(out, 0);
    text(out, "SFAT");
    put(out, 12u << 16 | uint32_t(files.size()));
    put(out, 0x65);
    for (const auto &file : files) {
        put(out, 0);
        put(out, 0);
        put(out, uint32_t(data.size()));
        append(data, file);
        put(out, uint32_t(data.size()));
    }
    append(out, data);
    return out;
}

static fs::path directory;
static void write(const fs::path &file, const Bytes &data) {
    std::ofstream(directory / file, std::ios::binary)
        .write(reinterpret_cast<const char *>(data.data()), std::streamsize(data.size()));
}
static ShaderFiles read(unsigned workers = 1, size_t memory = size_t(1) << 30) {
    const std::atomic<bool> cancel{};
    return gx2::read_shader_files({directory}, workers, cancel, {}, memory);
}
static ShaderFiles find(const Bytes &file, bool whole = true) {
    write("file", file);
    auto out = read();
    assert(out.files == 1 && !out.unreadable && !(whole && out.damaged));
    for (auto [v, p] : out.pairs) assert(v < out.vertex.size() && p < out.pixel.size());
    return out;
}
static void expect_pair(const Bytes &file) {
    const auto out = find(file);
    assert(out.vertex.size() == 1 && out.pixel.size() == 1 && out.pairs.size() == 1 &&
           out.pairs[0] == std::pair(0u, 0u));
    const auto &v = out.vertex[0], &p = out.pixel[0];
    assert(v.code == std::string(16, 1) && p.code == std::string(16, 101));
    assert(v.regs[4] == 0xffffff00 && v.regs[14] == 7 && v.regs[16] == 1 && v.regs[17] == 5 && v.regs[18] == 255 &&
           v.regs[48] == 255);
    assert(p.regs[2] == 0x14000001 && p.regs[4] == 1 && p.regs[5] == 0x100);
}

int main() {
    char name[] = "/tmp/shader_files_test.XXXXXX";
    assert(mkdtemp(name));
    directory = name;
    const std::vector<Bytes> plain{gfx2(1, 1), bahs(), fsha(true), fsha(false)};
    std::vector<Bytes> all;
    for (const auto &file : plain) {
        for (const auto &form : {file, yaz0(file), sarc({code(9), yaz0(file)})}) {
            expect_pair(form);
            all.push_back(form);
        }
        Bytes inside(64, 0);
        append(inside, file);
        expect_pair(inside);
    }
    // Vertex shaders without a pixel shader are kept: they can write streams.
    const auto lone = find(gfx2(2, 1));
    assert(lone.vertex.size() == 2 && lone.pairs.size() == 1);
    assert(find(Bytes(4096, 0x5a)).vertex.empty() && find({}).vertex.empty());

    // A stated size that the input cannot expand to is refused before it is allocated, and nesting ends.
    Bytes bomb;
    text(bomb, "Yaz0");
    put(bomb, 0xffffffff);
    bomb.resize(64);
    const auto refused = [](const Bytes &file) {
        const auto out = find(file, false);
        return out.damaged == 1 && out.vertex.empty();
    };
    assert(refused(bomb));
    Bytes nested = gfx2(1, 1);
    for (int i = 0; i < 12; ++i) nested = yaz0(nested);
    assert(refused(nested));

    // A program archive decides how many headers are looked at, but not how much memory that takes or for how long.
    {
        const auto unknown = many_headers(false, true, 60000, false);
        write("file", unknown);
        peak = live.load();
        const size_t before = live;
        const auto out = read();
        assert(out.vertex.size() == 1 && out.pixel.size() == 1 && !out.damaged && peak - before < 2 * unknown.size());
    }
    for (int form = 0; form < 4; ++form) {
        const bool old = form & 1, pixel = form & 2;
        const auto few = many_headers(old, pixel, 3000), many = many_headers(old, pixel, ShaderFiles::max_shaders + 9);
        assert(find(few).pairs.size() == 1);
        const auto out = find(many, false);
        assert(out.damaged == 1 && out.vertex.size() == 1);
        // The shaders found before a stop are returned. Stop at different times until one falls into the search, which
        // must then have some of the shaders and not all.
        constexpr size_t count = 60000;
        write("file", many_headers(old, pixel, count, true, true));
        using Clock = std::chrono::steady_clock;
        const auto start = Clock::now();
        const auto all = read();
        auto late = Clock::now() - start, early = late * 0;
        assert((pixel ? all.pixel : all.vertex).size() == count + 1);
        size_t some = 0;
        for (int i = 0; i < 200 && !some; ++i) {
            if (late - early < std::chrono::microseconds(50)) {
                early = early * 0;
                late = late * 2 + std::chrono::milliseconds(1);
            }
            const auto delay = (early + late) / 2;
            std::atomic<bool> stop{};
            std::jthread timer([&] {
                std::this_thread::sleep_for(delay);
                stop = true;
            });
            const auto part = gx2::read_shader_files({directory}, 1, stop, {});
            const size_t found = (pixel ? part.pixel : part.vertex).size();
            if (found > count) late = delay;
            else if (found <= 1) early = delay;
            else some = found;
        }
        assert(some);
    }

    size_t runs = 0;
    for (const auto &file : all) {
        for (size_t size = 0; size < file.size(); ++size, ++runs) find(Bytes(file.begin(), file.begin() + size), false);
        for (size_t at = 0; at + 4 <= file.size(); ++at)
            for (uint32_t value : {0u, 1u, 0x7fffffffu, 0x80000000u, 0xffffffffu, 0xfffffff0u, uint32_t(file.size())}) {
                auto bad = file;
                set(bad, at, value);
                find(bad, false);
                ++runs;
            }
    }

    // Many entries for the same bytes end the reading of a file, however small it is.
    Bytes repeated = sarc(std::vector<Bytes>(2000, Bytes{}));
    repeated.resize(repeated.size() + 4096);
    for (size_t i = 0; i < 2000; ++i) set(repeated, 32 + i * 16 + 12, 4096);
    write("file", repeated);
    assert(read().damaged == 0 && read(1, 100000).damaged == 1);

    fs::remove(directory / "file");
    fs::create_directory(directory / "sub");
    write("a", gfx2(2, 2));
    write("sub/b", yaz0(gfx2(3, 2)));
    write("c", code(3));
    write("d", bomb);
    fs::create_symlink("/", directory / "link");
    std::atomic<bool> cancel{};
    uint64_t last = 0;
    const auto one =
        gx2::read_shader_files({directory, directory / "missing"}, 1, cancel, [&](uint64_t done, uint64_t total) {
            assert(total == 4);
            last = done;
        });
    const auto four = read(4);
    assert(last == 4 && one.files == 4 && one.damaged == 1 && one.unreadable == 0 && one.without_shaders == 2 &&
           !one.dropped);
    assert(one.vertex.size() == 3 && one.pixel.size() == 2 && one.pairs.size() == 2);
    assert(one.vertex == four.vertex && one.pixel == four.pixel && one.pairs == four.pairs);
    // A progress report that throws ends every worker, and reaches the caller.
    bool thrown = false;
    try {
        gx2::read_shader_files({directory}, 4, cancel, [](uint64_t, uint64_t) { throw std::runtime_error("report"); });
    } catch (const std::runtime_error &) {
        thrown = true;
    }
    assert(thrown);

    // Files that do not fit in memory together are read one after another, and one that never fits is unreadable.
    for (int i = 0; i < 8; ++i) {
        Bytes file(700000, 0);
        append(file, yaz0(gfx2(4 + i, 1)));
        write("large" + std::to_string(i), file);
    }
    const auto tight = read(4, 1000000), roomy = read(4);
    assert(tight.vertex.size() == 11 && tight.vertex == roomy.vertex && tight.pairs == roomy.pairs &&
           tight.files == 12 && !tight.unreadable);
    assert(read(4, 600000).unreadable == 8);

    if (geteuid()) {
        fs::permissions(directory / "sub", fs::perms::none);
        assert(read().unreadable == 1);
        fs::permissions(directory / "sub", fs::perms::owner_all);
    }

    // Cancelling does not wait for the end of a large file.
    fs::remove_all(directory);
    fs::create_directory(directory);
    write("huge", {});
    fs::resize_file(directory / "huge", size_t(256) << 20);
    std::thread stop([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        cancel = true;
    });
    assert(gx2::read_shader_files({directory}, 2, cancel, {}).files == 0);
    stop.join();
    fs::remove_all(directory);
    std::printf("shader files: ok (%zu damaged inputs)\n", runs);
}
