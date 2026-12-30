#include "latte_capture.h"
#include <atomic>
#include <bit>
#include <cerrno>
#include <charconv>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace latte {
namespace {
static_assert(std::endian::native == std::endian::little);

constexpr char kMagic[8] = {'R', 'P', 'X', 'L', 'A', 'T', 'T', 'E'};
constexpr uint32_t kPage = 4096;
constexpr uint64_t kAddressSpace = 1ull << 32;
constexpr uint32_t kRingWords = 65536;

struct Header {
    char magic[8];
    uint32_t version, reserved;
    uint64_t title_id, payload, checksum;
};
static_assert(sizeof(Header) == 40);

struct Words {
    uint32_t first, second;
};
struct Scan {
    uint32_t address, width, height, pitch, format_class, shown;
};
struct Frame {
    uint64_t draws, retired;
    Scan scans[2];
};
struct Query {
    uint64_t value;
    uint32_t address, reserved;
};
struct TargetHead {
    uint32_t kind, address;
    std::array<uint32_t, 29> surface;
    uint32_t planes;
    uint64_t reload;
};
struct StateCounts {
    uint32_t open_queries, queries, query_samples, reserved;
};

template<class T>
std::span<const uint8_t> bytes_of(const T &value) {
    static_assert(std::has_unique_object_representations_v<T>);
    return {reinterpret_cast<const uint8_t *>(&value), sizeof value};
}

// The header's own fields follow the records, whose size is unknown until the end.
uint64_t seal(CaptureChecksum sum, uint64_t title_id, uint64_t payload) {
    sum.add(&title_id, 8);
    sum.add(&payload, 8);
    return sum.value;
}

class Reader {
    const std::string &path;
    std::span<const uint8_t> left;
    std::vector<bool> mapped = std::vector<bool>(kAddressSpace / kPage);
    CaptureFile &out;

    [[noreturn]] void fail(const std::string &reason) const {
        throw std::runtime_error("Latte capture " + path + ": " + reason);
    }
    std::span<const uint8_t> take(std::span<const uint8_t> &from, size_t size, const char *what) const {
        if (size > from.size()) fail(std::string("bad ") + what + " length");
        const auto head = from.first(size);
        from = from.subspan(size);
        return head;
    }
    template<class T>
    T read(std::span<const uint8_t> &from, const char *what) const {
        static_assert(std::is_trivially_copyable_v<T>);
        T value;
        std::memcpy(&value, take(from, sizeof value, what).data(), sizeof value);
        return value;
    }
    void state(std::span<const uint8_t> body) {
        auto &s = out.state;
        s.fixed = read<ProcessorState::Fixed>(body, "processor state");
        if (s.fixed.read_index >= kRingWords || s.fixed.write_index >= kRingWords) fail("bad ring index");
        const auto counts = read<StateCounts>(body, "processor state");
        auto queries = [&](uint32_t count, auto &list) {
            for (uint32_t i = 0; i < count; ++i) {
                const auto query = read<Query>(body, "query");
                list.emplace_back(query.address, query.value);
            }
        };
        for (uint32_t i = 0; i < counts.open_queries; ++i) s.open_queries.push_back(read<Query>(body, "query").address);
        queries(counts.queries, s.queries);
        queries(counts.query_samples, s.query_samples);
        if (!body.empty()) fail("bad processor state length");
    }
    bool mapped_range(uint64_t begin, uint64_t size) const {
        if (!size || begin + size > kAddressSpace) return false;
        for (uint64_t page = begin / kPage; page * kPage < begin + size; ++page)
            if (!mapped[page]) return false;
        return true;
    }
    void target(std::span<const uint8_t> body) {
        const auto head = read<TargetHead>(body, "target");
        if (head.kind >= SavedTarget::Count || body.size() != uint64_t(head.planes) * sizeof(Words)) fail("bad target");
        SavedTarget to{SavedTarget::Kind(head.kind), head.address, head.surface, {}, head.reload};
        uint32_t mips = 0, layers = 0; // only images have planes
        if (to.kind != SavedTarget::MultisampleDepth) {
            // The order of gx2::Surface, which is big-endian.
            auto field = [&](unsigned i) { return __builtin_bswap32(head.surface[i]); };
            for (unsigned i = 1; i < 4; ++i)
                if (field(i) > 16384) fail("bad target size");
            if (!field(1) || !field(2) || field(4) > 15 || field(6) > 3) fail("bad target size");
            if (!mapped_range(field(9), field(8)) || (field(10) && !mapped_range(field(11), field(10))))
                fail("target outside the mapped ranges");
            if (to.kind != SavedTarget::Described) {
                // As the renderer sizes the image: only a 3D one shrinks in depth, and 1D and 2D ones
                // have a single layer whatever their depth says.
                const uint32_t dim = field(0), depth = field(3);
                mips = std::clamp<uint32_t>(field(4), 1,
                                            std::bit_width(std::max({field(1), field(2), dim == 2 ? depth : 1u})));
                layers = dim < 2 || dim == 6 ? 1 : depth;
                if (!layers) fail("bad target size");
            }
        }
        while (!body.empty()) {
            const auto plane = read<Words>(body, "target");
            if (plane.first >= mips || plane.second >= layers) fail("bad target plane");
            to.planes.emplace_back(plane.first, plane.second);
        }
        if (to.planes.empty() != !layers) fail("bad target planes");
        out.targets.push_back(std::move(to));
    }
    CaptureFrame frame(std::span<const uint8_t> body) const {
        const auto from = read<Frame>(body, "frame");
        if (!body.empty()) fail("bad frame length");
        CaptureFrame to;
        to.draws = from.draws;
        to.retired = from.retired;
        for (unsigned i = 0; i < 2; ++i) {
            const auto &s = from.scans[i];
            to.scans[i] = {s.address, s.width, s.height, s.pitch, s.format_class, s.shown ? 1u : 0u};
        }
        return to;
    }
    // Returns false for a record that is not an event of its own.
    bool event(CaptureEvent &e, std::span<const uint8_t> body) {
        switch (e.kind) {
        case CaptureKind::Map: {
            const auto range = read<Words>(body, "mapping");
            if (!body.empty() || !range.second || (range.first | range.second) % kPage ||
                uint64_t(range.first) + range.second > kAddressSpace)
                fail("bad mapping");
            std::fill_n(mapped.begin() + range.first / kPage, range.second / kPage, true);
            e.address = range.first;
            e.value = range.second;
            return true;
        }
        case CaptureKind::Memory: {
            e.address = read<Words>(body, "memory").first;
            e.bytes = body;
            if (!mapped_range(e.address, body.size())) fail("memory outside the mapped ranges");
            return true;
        }
        case CaptureKind::Submission:
            e.value = read<Words>(body, "submission").first;
            e.bytes = body;
            if (body.empty() || body.size() % 4 || body.size() >= kRingWords * 4u || (e.value & 0x00800000))
                fail("bad submission");
            return true;
        case CaptureKind::Register: {
            const auto write = read<Words>(body, "register write");
            if (!body.empty() || write.first % 4 || write.first >= sizeof out.state.fixed.registers)
                fail("bad register write");
            e.address = write.first;
            e.value = write.second;
            return true;
        }
        case CaptureKind::Wait:
            e.value = read<Words>(body, "wait").first;
            if (!body.empty() || e.value > 1) fail("bad wait");
            return true;
        case CaptureKind::Clock:
            out.clocks.push_back(read<uint64_t>(body, "clock"));
            if (!body.empty()) fail("bad clock length");
            return false;
        case CaptureKind::Frame:
            e.value = uint32_t(out.frames.size());
            out.frames.push_back(frame(body));
            return true;
        default: fail("unknown record");
        }
    }

public:
    Reader(const std::string &path, CaptureFile &out) : path(path), out(out) {}

    void run() {
        const std::unique_ptr<std::FILE, int (*)(std::FILE *)> file(std::fopen(path.c_str(), "rb"), std::fclose);
        if (!file) fail(std::string("cannot open: ") + std::strerror(errno));
        Header header;
        if (std::fread(&header, sizeof header, 1, file.get()) != 1) fail("truncated");
        if (std::memcmp(header.magic, kMagic, sizeof kMagic)) fail("not a Latte capture");
        if (header.reserved) fail("damaged header");
        if (header.version != kCaptureVersion)
            fail("format version " + std::to_string(header.version) + ", but this build reads version " +
                 std::to_string(kCaptureVersion));
        // The header's size is only believed once the file turns out to have it.
        auto &data = out.storage;
        constexpr size_t kChunk = 64u << 20;
        for (size_t got = kChunk; got == kChunk;) {
            const size_t at = data.size();
            data.resize(at + kChunk);
            got = std::fread(data.data() + at, 1, kChunk, file.get());
            data.resize(at + got);
        }
        if (std::ferror(file.get())) fail("cannot read");
        if (data.size() < header.payload) fail("truncated or damaged size");
        if (data.size() > header.payload || data.size() % 8) fail("bad size");
        CaptureChecksum sum;
        sum.add(data.data(), data.size());
        if (seal(sum, header.title_id, header.payload) != header.checksum) fail("damaged: the checksum does not match");

        out.title_id = header.title_id;
        left = data;
        for (bool started = false, shown = false;;) {
            const auto [kind, size] = read<Words>(left, "record");
            const auto body = take(left, size, "record");
            take(left, (8 - size % 8) % 8, "record");
            CaptureEvent e{CaptureKind(kind)};
            if (e.kind == CaptureKind::End) {
                if (!left.empty()) fail("records after the end");
                if (out.frames.empty()) fail("no frames");
                return;
            }
            if (e.kind == CaptureKind::State) {
                if (std::exchange(started, true)) fail("second processor state");
                state(body);
                continue;
            }
            if (e.kind == CaptureKind::Target) {
                if (started) fail("target after the processor state");
                target(body);
                continue;
            }
            if (!started && e.kind == CaptureKind::Frame) {
                if (std::exchange(shown, true)) fail("second frame before the processor state");
                out.shown = frame(body);
                continue;
            }
            if (!started && e.kind != CaptureKind::Map && e.kind != CaptureKind::Memory)
                fail("events before the processor state");
            if (event(e, body)) (started ? out.events : out.initial).push_back(e);
        }
    }
};
}

void CaptureChecksum::add(const void *data, size_t size) {
    const auto *p = static_cast<const uint8_t *>(data);
    for (const auto *end = p + size; p != end; p += 8) {
        uint64_t word;
        std::memcpy(&word, p, 8);
        value = std::rotl((value ^ word) * 0x9E3779B185EBCA87ull, 31);
    }
}

CaptureFile read_capture(const std::string &path) {
    CaptureFile file;
    Reader(path, file).run();
    return file;
}

CaptureWriter::CaptureWriter(const std::string &path, uint64_t title_id)
    : path(path), partial(path + ".partial"), file(std::fopen(partial.c_str(), "wb")), title_id(title_id) {
    const Header unfinished{};
    if (file && std::fwrite(&unfinished, sizeof unfinished, 1, file) == 1) return;
    const std::string reason = std::strerror(errno);
    discard();
    throw std::runtime_error("cannot create " + partial + ": " + reason);
}

CaptureWriter::~CaptureWriter() { discard(); }

void CaptureWriter::discard() {
    if (!file) return;
    std::fclose(std::exchange(file, nullptr));
    std::remove(partial.c_str());
}

void CaptureWriter::put(std::span<const uint8_t> bytes) {
    const size_t whole = bytes.size() & ~size_t(7), rest = bytes.size() - whole;
    uint8_t last[8]{};
    if (rest) std::memcpy(last, bytes.data() + whole, rest);
    checksum.add(bytes.data(), whole);
    if (rest) checksum.add(last, 8);
    payload += whole + (rest ? 8 : 0);
    if (std::fwrite(bytes.data(), 1, whole, file) != whole || (rest && std::fwrite(last, 1, 8, file) != 8))
        throw std::runtime_error("cannot write " + partial + ": " + std::strerror(errno));
}

template<class T>
void CaptureWriter::record(CaptureKind kind, const T &head, std::span<const uint8_t> bytes) {
    static_assert(sizeof head % 8 == 0);
    put(bytes_of(Words{uint32_t(kind), uint32_t(sizeof head + bytes.size())}));
    put(bytes_of(head));
    put(bytes);
}

void CaptureWriter::map(uint32_t address, uint32_t size) { record(CaptureKind::Map, Words{address, size}); }
void CaptureWriter::memory(uint32_t address, std::span<const uint8_t> bytes) {
    record(CaptureKind::Memory, Words{address, 0}, bytes);
}
void CaptureWriter::submission(uint32_t flags, std::span<const uint8_t> bytes) {
    record(CaptureKind::Submission, Words{flags, 0}, bytes);
}
void CaptureWriter::write_register(uint32_t offset, uint32_t value) {
    record(CaptureKind::Register, Words{offset, value});
}
void CaptureWriter::clock(uint64_t value) { record(CaptureKind::Clock, value); }
void CaptureWriter::wait(bool blocked) { record(CaptureKind::Wait, Words{blocked, 0}); }

void CaptureWriter::target(const SavedTarget &target) {
    std::vector<Words> planes;
    for (auto [mip, layer] : target.planes) planes.push_back({mip, layer});
    record(CaptureKind::Target,
           TargetHead{target.kind, target.address, target.surface, uint32_t(planes.size()), target.reload},
           {reinterpret_cast<const uint8_t *>(planes.data()), planes.size() * sizeof(Words)});
}

void CaptureWriter::state(const ProcessorState &state) {
    std::vector<Query> queries;
    for (auto address : state.open_queries) queries.push_back({0, address, 0});
    for (const auto &list : {state.queries, state.query_samples})
        for (auto [address, value] : list) queries.push_back({value, address, 0});
    struct Head {
        ProcessorState::Fixed fixed;
        StateCounts counts;
    };
    const auto head = std::make_unique<Head>(Head{state.fixed,
                                                  {uint32_t(state.open_queries.size()), uint32_t(state.queries.size()),
                                                   uint32_t(state.query_samples.size()), 0}});
    record(CaptureKind::State, *head,
           {reinterpret_cast<const uint8_t *>(queries.data()), queries.size() * sizeof(Query)});
}

void CaptureWriter::frame(const CaptureFrame &frame) {
    Frame to{frame.draws, frame.retired, {}};
    for (unsigned i = 0; i < 2; ++i) {
        const auto &s = frame.scans[i];
        to.scans[i] = {s.addr, s.width, s.height, s.pitch, s.format_class, s.flips != 0};
    }
    record(CaptureKind::Frame, to);
}

void CaptureWriter::finish() {
    put(bytes_of(Words{uint32_t(CaptureKind::End), 0}));
    Header header{{}, kCaptureVersion, 0, title_id, payload, seal(checksum, title_id, payload)};
    std::memcpy(header.magic, kMagic, sizeof kMagic);
    const bool written = !std::fseek(file, 0, SEEK_SET) && std::fwrite(&header, sizeof header, 1, file) == 1;
    const bool closed = !std::fclose(std::exchange(file, nullptr));
    if (written && closed && platform::replace_file(partial.c_str(), path.c_str())) return;
    const std::string reason = std::strerror(errno);
    std::remove(partial.c_str());
    throw std::runtime_error("cannot finish " + path + ": " + reason);
}

namespace {
// One title's window per run, whichever process gets there first.
std::atomic<bool> claimed{};

uint32_t frames_from(const char *name, uint32_t fallback, uint32_t least) {
    const char *text = std::getenv(name);
    if (!text || !*text) return fallback;
    const char *end = text + std::strlen(text);
    uint32_t value;
    const auto [next, error] = std::from_chars(text, end, value);
    if (error != std::errc{} || next != end || value < least) fatal("%s expects a frame count, got %s", name, text);
    return value;
}
}

std::unique_ptr<Capture> Capture::from_environment() {
    const char *path = std::getenv("RECOMP_LATTE_CAPTURE");
    if (!path || !*path) return {};
    auto capture = std::make_unique<Capture>();
    capture->path = path;
    capture->first_frame = frames_from("RECOMP_LATTE_CAPTURE_START", 0, 0);
    capture->frame_count = frames_from("RECOMP_LATTE_CAPTURE_FRAMES", 300, 1);
    return capture;
}

Capture::~Capture() { release(); }

void Capture::release() {
    writer.reset();
    if (shadow) platform::unmap(std::exchange(shadow, nullptr), kAddressSpace);
}

void Capture::fail(const char *reason) {
    if (state == State::Done) return;
    if (state == State::Waiting) log_line("Latte capture never started: %s", reason);
    else {
        log_line("Latte capture failed after %u of %u frames: %s", recorded, frame_count, reason);
        claimed = false;
    }
    state = State::Done;
    release();
}

template<class Write>
void Capture::write(Write &&body) {
    if (state != State::Recording) return;
    try {
        body();
    } catch (const std::runtime_error &e) {
        fail(e.what());
    }
}

void Capture::start(const Processor &cp, std::span<const SavedTarget> targets) {
    if (claimed.exchange(true)) return fail("another title is being captured");
    state = State::Recording;
    write([&] {
        shadow = platform::map(kAddressSpace);
        if (!shadow) throw std::runtime_error("cannot map the memory copy");
        const auto *bundle = current_process().bundle;
        writer = std::make_unique<CaptureWriter>(path, bundle ? bundle->title_id : 0);
        // The empty copy leaves out memory that is still zero.
        memory();
        if (!writer) return;
        for (const auto &target : targets) writer->target(target);
        writer->frame({{last[0], last[1]}, cp.draws, cp.retired});
        writer->state(cp.save_state());
    });
    if (state == State::Recording) log_line("Latte capture started after frame %u", shown);
}

void Capture::memory() {
    write([&] {
        const auto ranges = mapped_ranges();
        for (const auto &range : ranges) {
            // Mappings only grow, so what is new lies between the known ranges.
            uint64_t at = range.begin;
            auto add = [&](uint64_t end) {
                if (at < end) writer->map(uint32_t(at), uint32_t(end - at));
            };
            for (const auto &known : mapped) {
                if (known.end <= at || known.begin >= range.end) continue;
                add(known.begin);
                at = known.end;
            }
            add(range.end);
        }
        mapped = ranges;
        for (const auto &range : mapped)
            changed_pieces(MEM(0), shadow, range, [&](uint32_t address, std::span<const uint8_t> bytes) {
                writer->memory(address, bytes);
                std::memcpy(shadow + address, bytes.data(), bytes.size());
            });
    });
}

void Capture::submission(uint32_t flags, std::span<const uint8_t> bytes) {
    write([&] { writer->submission(flags, bytes); });
}

void Capture::write_register(uint32_t offset, uint32_t value) {
    write([&] { writer->write_register(offset, value); });
}

void Capture::clock(uint64_t value) {
    write([&] { writer->clock(value); });
}

void Capture::wait(bool blocked) {
    memory();
    write([&] { writer->wait(blocked); });
}

void Capture::frame(const avm::ScanBuffer (&scans)[2], const Processor &cp) {
    ++shown;
    CaptureFrame frame{{scans[0], scans[1]}, cp.draws, cp.retired};
    for (unsigned i = 0; i < 2; ++i) {
        if (last[i].flips == scans[i].flips) frame.scans[i].flips = 0;
        else if (scans[i].flips) last[i] = scans[i];
    }
    write([&] {
        writer->frame(frame);
        if (++recorded < frame_count) return;
        writer->finish();
        state = State::Done;
        release();
        log_line("wrote %s (%u frames)", path.c_str(), recorded);
    });
}
}
