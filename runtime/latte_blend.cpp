#include "latte_blend.h"
#include "display.h"
#include "runtime.h"
#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <unordered_map>

namespace latte::blend {
namespace {
constexpr uint32_t kNone = UINT32_MAX, kMaxBlock = 4096 * 16;

uint64_t mix(uint64_t h, uint64_t v) {
    h = (h ^ v) * 0x9E3779B97F4A7C15ull;
    return h ^ (h >> 29);
}
uint64_t hash_bytes(const uint8_t *p, size_t n) {
    uint64_t h = n, v;
    for (; n >= 8; p += 8, n -= 8) {
        std::memcpy(&v,p,8);
        h = mix(h,v);
    }
    v = 0;
    std::memcpy(&v,p,n);
    return mix(h,v);
}

// Constants of one binding, in host byte order. Slots 0..31 are blocks, 32 is the register file.
struct Constants {
    uint8_t stage, slot;
    uint32_t at, words; // in Frame::words
};
struct DrawRecord {
    uint64_t strong, weak, shaders, size;
    uint32_t vertex_bytes;
    uint32_t vertices;
    uint32_t order; // position among the draws with the same target size
    uint64_t vertex_data;
    std::vector<Constants> constants;
    std::vector<uint32_t> targets, textures;
    bool vertex_textures, stream_out;
};
struct Frame {
    std::vector<uint32_t> words;
    std::unordered_map<uint64_t, uint32_t> known; // address and size, to the copy in words
    std::vector<DrawRecord> draws;
    std::unordered_map<uint64_t, uint64_t> buffers; // vertex data hashes
    std::unordered_map<uint32_t, uint64_t> sizes; // vertices drawn with depth, by target width and height
    uint64_t most = 0;
    uint32_t scene = 0; // the size with the most
};

// Zero, or a size that a matrix, a position, a color or a factor can have. Small integers and most
// packed values are denormal or huge as floats.
bool plausible(uint32_t word) {
    const float v = std::bit_cast<float>(word);
    return !(word & 0x7FFFFFFF) || (std::isfinite(v) && std::abs(v) > 1e-12f && std::abs(v) < 1e12f);
}
uint32_t blend_word(uint32_t a, uint32_t b, float t) {
    if (a == b || !plausible(a) || !plausible(b)) return b;
    const float x = std::bit_cast<float>(a), y = std::bit_cast<float>(b), v = x + t * (y - x);
    return std::isfinite(v) ? std::bit_cast<uint32_t>(v) : b;
}

// A 3x4 row matrix that turns, moves and scales. Its rotation part, column scales and translation.
struct Rigid { double r[3][3], s[3], t[3]; };
std::optional<Rigid> rigid(const uint32_t *w) {
    Rigid m;
    for (int i = 0; i < 12; ++i) {
        if (!plausible(w[i])) return {};
        const double v = std::bit_cast<float>(w[i]);
        if (i % 4 == 3) m.t[i/4] = v;
        else m.r[i/4][i%4] = v;
    }
    for (int c = 0; c < 3; ++c) {
        m.s[c] = std::sqrt(m.r[0][c]*m.r[0][c]+m.r[1][c]*m.r[1][c]+m.r[2][c]*m.r[2][c]);
        if (m.s[c] < 1e-6) return {};
        for (int r = 0; r < 3; ++r) m.r[r][c] /= m.s[c];
    }
    auto dot = [&](int a, int b) { return m.r[0][a]*m.r[0][b]+m.r[1][a]*m.r[1][b]+m.r[2][a]*m.r[2][b]; };
    if (std::abs(dot(0,1)) > 1e-3 || std::abs(dot(0,2)) > 1e-3 || std::abs(dot(1,2)) > 1e-3) return {};
    const double det = m.r[0][0]*(m.r[1][1]*m.r[2][2]-m.r[1][2]*m.r[2][1])-m.r[0][1]*(m.r[1][0]*m.r[2][2]-m.r[1][2]*m.r[2][0])
                      +m.r[0][2]*(m.r[1][0]*m.r[2][1]-m.r[1][1]*m.r[2][0]);
    if (det < 0) return {};
    return m;
}
// Moves from a to b along a screw: a turn about one axis. Averaging the entries shrinks what turns far.
bool blend_rigid(const uint32_t *wa, const uint32_t *wb, uint32_t *out, float t) {
    const auto a = rigid(wa), b = rigid(wb);
    if (!a || !b) return false;
    double d[3][3], move[3];
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) d[i][j] = b->r[i][0]*a->r[j][0]+b->r[i][1]*a->r[j][1]+b->r[i][2]*a->r[j][2];
    for (int i = 0; i < 3; ++i) move[i] = b->t[i]-(d[i][0]*a->t[0]+d[i][1]*a->t[1]+d[i][2]*a->t[2]);
    const double cosine = std::clamp((d[0][0]+d[1][1]+d[2][2]-1)/2,-1.,1.), angle = std::acos(cosine);
    // Averaging is exact enough for a small turn, and the axis is not defined well at half a turn.
    if (angle < 0.03 || angle > 3.1) return false;
    const double k = 1/(2*std::sin(angle));
    const double n[3] = {(d[2][1]-d[1][2])*k,(d[0][2]-d[2][0])*k,(d[1][0]-d[0][1])*k};
    const double along = move[0]*n[0]+move[1]*n[1]+move[2]*n[2];
    double across[3], center[3];
    for (int i = 0; i < 3; ++i) across[i] = move[i]-along*n[i];
    const double half = 0.5/std::tan(angle/2);
    for (int i = 0; i < 3; ++i) center[i] = 0.5*across[i]+half*(n[(i+1)%3]*across[(i+2)%3]-n[(i+2)%3]*across[(i+1)%3]);
    const double c = std::cos(angle*t), s = std::sin(angle*t);
    double r[3][3];
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) r[i][j] = (1-c)*n[i]*n[j]+(i == j ? c : 0);
    r[0][1] -= s*n[2]; r[0][2] += s*n[1]; r[1][0] += s*n[2]; r[1][2] -= s*n[0]; r[2][0] -= s*n[1]; r[2][1] += s*n[0];
    for (int i = 0; i < 3; ++i) {
        double shift = center[i]+along*t*n[i];
        for (int j = 0; j < 3; ++j) {
            const double turned = r[i][0]*a->r[0][j]+r[i][1]*a->r[1][j]+r[i][2]*a->r[2][j];
            out[i*4+j] = std::bit_cast<uint32_t>(float(turned*(a->s[j]+t*(b->s[j]-a->s[j]))));
            shift += r[i][j]*(a->t[j]-center[j]);
        }
        out[i*4+3] = std::bit_cast<uint32_t>(float(shift));
    }
    return true;
}
void blend_constants(const uint32_t *a, const uint32_t *b, uint32_t *out, uint32_t words, float t, bool matrices) {
    for (uint32_t w = 0; w < words;) {
        if (matrices && w % 4 == 0 && w+12 <= words && std::memcmp(a+w,b+w,48) && blend_rigid(a+w,b+w,out+w,t)) {
            w += 12;
            continue;
        }
        out[w] = blend_word(a[w],b[w],t);
        ++w;
    }
}

// How different two draws' constants are, 0 to 1.
double distance(const Frame &fa, const DrawRecord &a, const Frame &fb, const DrawRecord &b) {
    double sum = 0;
    size_t n = 0;
    if (a.constants.size() != b.constants.size()) return 1;
    for (size_t i = 0; i < a.constants.size(); ++i) {
        const auto &x = a.constants[i], &y = b.constants[i];
        if (x.slot != y.slot || x.stage != y.stage || x.words != y.words) return 1;
        const uint32_t *p = &fa.words[x.at], *q = &fb.words[y.at];
        for (uint32_t w = 0; w < std::min(x.words,1024u); ++w) {
            if (p[w] == q[w]) {
                n += (p[w] & 0x7FFFFFFF) != 0;
                continue;
            }
            ++n;
            if (!plausible(p[w]) || !plausible(q[w])) {
                sum += 1;
                continue;
            }
            const double u = std::bit_cast<float>(p[w]), v = std::bit_cast<float>(q[w]);
            sum += std::min(1.,std::abs(u-v)/(std::abs(u)+std::abs(v)+1e-9));
        }
    }
    return n ? sum/double(n) : 0;
}

enum Kind : uint8_t { Unmatched, Unique, Ordered, Uneven, Weak };
struct Match {
    std::vector<uint32_t> to; // per draw of b, the draw of a
    std::vector<Kind> kind;
    std::vector<double> cost;
};

// Pairs the draws of b with those of a. Draws with equal keys go to the nearest constants.
Match match(const Frame &a, const Frame &b) {
    Match m{std::vector<uint32_t>(b.draws.size(),kNone),std::vector<Kind>(b.draws.size(),Unmatched),
            std::vector<double>(b.draws.size(),0)};
    std::vector<bool> used(a.draws.size());
    auto pass = [&](uint64_t DrawRecord::*key, bool weak) {
        std::unordered_map<uint64_t, std::pair<std::vector<uint32_t>, std::vector<uint32_t>>> buckets;
        for (uint32_t i = 0; i < a.draws.size(); ++i)
            if (!used[i]) buckets[a.draws[i].*key].first.push_back(i);
        for (uint32_t i = 0; i < b.draws.size(); ++i)
            if (m.to[i] == kNone) buckets[b.draws[i].*key].second.push_back(i);
        for (const auto &[hash, bucket] : buckets) {
            const auto &[from, to] = bucket;
            if (from.empty() || to.empty()) continue;
            const Kind kind = weak ? Weak : from.size() == 1 && to.size() == 1 ? Unique
                                   : from.size() == to.size() ? Ordered : Uneven;
            struct Pair { double cost; uint32_t from, to; };
            std::vector<Pair> pairs;
            // Large buckets only look near the same place in the frame.
            const int window = from.size() * to.size() > 40000 ? 32 : INT32_MAX / 2;
            for (int j = 0; j < int(to.size()); ++j)
                for (int i = std::max(0,j-window); i < int(std::min<int64_t>(from.size(),int64_t(j)+window+1)); ++i) {
                    const auto &x = a.draws[from[i]], &y = b.draws[to[j]];
                    const double shift = std::abs(double(x.order)-double(y.order))/double(std::max(x.order,y.order)+1);
                    pairs.push_back({distance(a,x,b,y)+0.05*shift+1e-6*std::abs(i-j),from[i],to[j]});
                }
            std::ranges::sort(pairs,{},&Pair::cost);
            for (const auto &p : pairs) {
                if (used[p.from] || m.to[p.to] != kNone) continue;
                used[p.from] = true;
                m.to[p.to] = p.from;
                m.kind[p.to] = kind;
                m.cost[p.to] = p.cost;
            }
        }
    };
    pass(&DrawRecord::strong,false);
    pass(&DrawRecord::weak,true);
    return m;
}
} // namespace

Options Options::from_environment() {
    Options o;
    const char *modes = getenv("RECOMP_LATTE_BLEND");
    for (const char *p = modes; p && *p;) {
        Mode m;
        int used = 0;
        if (std::sscanf(p,"%u:%f%n",&m.gap,&m.t,&used) != 2 || m.gap < 1 || m.gap > 4)
            throw std::invalid_argument("RECOMP_LATTE_BLEND expects <gap>:<t>[,...]");
        o.modes.push_back(m);
        p += used;
        if (*p == ',') ++p;
    }
    if (const char *f = getenv("RECOMP_LATTE_BLEND_FRAMES"))
        if (std::sscanf(f,"%u:%u:%u",&o.first,&o.step,&o.count) != 3 || !o.step)
            throw std::invalid_argument("RECOMP_LATTE_BLEND_FRAMES expects <first>:<step>:<count>");
    if (const char *d = getenv("RECOMP_LATTE_BLEND_DIR")) o.directory = d;
    return o;
}

struct Session::Impl {
    Options options;
    std::vector<Frame> frames;
    size_t whole = 0;
    std::map<std::pair<size_t, size_t>, Match> matches; // (from, to)
    unsigned pass = 0;
    size_t frame = 0, draw = 0;
    // Guest address space that the capture leaves unused, for blended blocks.
    uint32_t arena = 0, arena_next = 0;
    static constexpr uint32_t kArena = 128u << 20;
    gx2::State state;
    gx2::ShaderRegisters registers;
    uint32_t alu[2][1024];
    uint64_t generation = 1ull << 48;
    std::map<size_t, size_t> blended_frames;
    uint64_t blend_ns = 0, blended_words = 0, blended_draws = 0, skipped_draws = 0;
    struct {
        const gx2::State *s = nullptr;
        uint32_t mode, count, index, instances;
        bool noted[2];
        gx2::abi::StageCapabilities caps[2];
        uint32_t textures[2];
        std::vector<std::pair<uint32_t, std::span<const uint8_t>>> buffers;
    } current;

    const Mode *mode() const { return pass >= 2 && pass-2 < options.modes.size() ? &options.modes[pass-2] : nullptr; }
    bool selected(size_t f) const {
        return f >= options.first && (f-options.first) % options.step == 0 &&
               (f-options.first) / options.step < options.count;
    }
    const Match &matched(size_t from, size_t to) {
        auto [it, fresh] = matches.try_emplace({from,to});
        if (fresh) it->second = match(frames[from],frames[to]);
        return it->second;
    }

    std::set<uint32_t> scans;
    std::map<uint32_t, size_t> drawn; // scan buffer to the frame that drew it last
    bool in_scans = false;
    // A frame starts at the first draw after the ones to the scan buffers. Flips can come later, and two at once.
    void cut(const gx2::State &s) {
        const bool scan = s.color_set[0] && scans.contains(s.color_buffers[0].surface.image);
        if (!scan && in_scans) start_frame(frame+1);
        in_scans = scan;
        if (scan) drawn[s.color_buffers[0].surface.image] = frame;
    }
    void start_frame(size_t next) {
        frame = next;
        draw = 0;
        if (!pass) frames.emplace_back();
        // Matching is measured on its own, not as a part of drawing.
        if (const auto *m = mode(); m && selected(frame) && frame >= m->gap && frame < frames.size()) matched(frame-m->gap,frame);
    }

    void find_arena() {
        for (uint64_t at = 0x60000000; at + kArena <= 0xF0000000ull; at += kArena) {
            bool free = true;
            for (const auto &r : mapped_ranges()) free = free && (r.end <= at || r.begin >= at+kArena);
            if (!free) continue;
            mem_commit(uint32_t(at),kArena);
            arena = arena_next = uint32_t(at);
            return;
        }
        throw std::runtime_error("no unused guest memory for blended constants");
    }
    uint32_t reserve(uint32_t bytes) {
        bytes = (bytes+255) & ~255u;
        if (arena_next+bytes > arena+kArena) arena_next = arena;
        return std::exchange(arena_next,arena_next+bytes);
    }

    uint32_t copy(Frame &f, uint64_t key, const void *bytes, uint32_t words) {
        // The same address can hold other constants later in the frame.
        key = mix(key,hash_bytes(static_cast<const uint8_t *>(bytes),words*4));
        auto [it, fresh] = f.known.try_emplace(key,uint32_t(f.words.size()));
        if (fresh) {
            f.words.resize(f.words.size()+words);
            std::memcpy(&f.words[it->second],bytes,words*4);
        }
        return it->second;
    }

    uint64_t scene_vertices(Frame &f, uint32_t size) const { return f.sizes[size] += current.count; }

    void record() {
        const auto &s = *current.s;
        const auto &regs = *s.shader_regs;
        Frame &f = frames.back();
        DrawRecord d{};
        d.vertices = current.count*std::max(current.instances,1u);
        d.stream_out = regs.stream_out;
        uint64_t weak = mix(mix(s.vertex_shader,s.pixel_shader),mix(current.mode,current.count));
        weak = mix(weak,current.instances);
        weak = mix(weak,s.geometry_shader);
        for (unsigned i = 0; i < 8; ++i) {
            if (!s.color_set[i]) continue;
            const auto &c = s.color_buffers[i].surface;
            // Not the size: a title can change its resolution from frame to frame.
            weak = mix(weak,mix(i,uint32_t(c.format)));
            if (s.depth_set && scene_vertices(f,uint32_t(c.width) << 16 | uint32_t(c.height)) > f.most) {
                f.most = f.sizes[uint32_t(c.width) << 16 | uint32_t(c.height)];
                f.scene = uint32_t(c.width) << 16 | uint32_t(c.height);
            }
            d.targets.push_back(c.image);
        }
        if (s.depth_set) {
            const auto &c = s.depth_buffer.surface;
            weak = mix(weak,mix(8,uint32_t(c.format)));
            d.targets.push_back(c.image);
        }
        d.order = uint32_t(f.draws.size());
        uint64_t strong = mix(weak,current.index);
        for (const auto &[address, bytes] : current.buffers) {
            strong = mix(strong,mix(address,bytes.size()));
            auto [it, fresh] = f.buffers.try_emplace(uint64_t(address) << 32 | bytes.size());
            if (fresh) it->second = hash_bytes(bytes.data(),bytes.size());
            d.vertex_data = mix(d.vertex_data,it->second);
            d.vertex_bytes = std::max(d.vertex_bytes,uint32_t(bytes.size()));
        }
        for (unsigned stage = 0; stage < 2; ++stage) {
            // A stage that the draw left out, such as the pixel stage of a depth-only draw.
            if (!current.noted[stage] && current.noted[!stage]) continue;
            const auto *textures = stage ? s.pixel_textures : s.vertex_textures;
            const auto *set = stage ? s.pixel_texture_set : s.vertex_texture_set;
            const uint32_t used = current.noted[stage] ? current.textures[stage] : 0xFFFF;
            for (unsigned i = 0; i < 16; ++i) {
                if (!set[i] || !(used & (1u << i))) continue;
                d.textures.push_back(textures[i].surface.image);
                if (!stage) d.vertex_textures = true;
            }
            const auto *blocks = stage ? s.pixel_blocks : s.vertex_blocks;
            for (unsigned i = 0; i < 32; ++i) {
                uint32_t size = std::min(blocks[i].size,kMaxBlock);
                if (current.noted[stage]) {
                    if (!(current.caps[stage].block_mask & (1u << i))) continue;
                    size = std::min(size,current.caps[stage].block_entries[i]*16);
                }
                const auto *bytes = blocks[i].addr && size ? mapped_memory(blocks[i].addr,size) : nullptr;
                if (!bytes) continue;
                d.constants.push_back({uint8_t(stage),uint8_t(i),copy(f,mix(blocks[i].addr,size),bytes,size/4),size/4});
            }
            const auto *words = stage ? regs.ps_constants : regs.vs_constants;
            const uint32_t count = current.noted[stage] ? std::min(current.caps[stage].alu_vector_count,256u)*4 : 1024;
            if (words && count) d.constants.push_back({uint8_t(stage),32,copy(f,stage,words,count),count});
        }
        d.weak = weak;
        d.shaders = mix(s.vertex_shader,s.pixel_shader);
        d.size = mix(current.count,current.instances);
        d.strong = strong;
        f.draws.push_back(std::move(d));
    }

    const gx2::State &apply(const gx2::State &s, const Mode &m) {
        const auto start = std::chrono::steady_clock::now();
        const Frame &fb = frames[frame], &fa = frames[frame-m.gap];
        const auto &pairs = matched(frame-m.gap,frame);
        // Find the recorded draw again when an occlusion result dropped or added some before it.
        const uint64_t shaders = mix(s.vertex_shader,s.pixel_shader), size = mix(current.count,current.instances);
        size_t at = draw;
        while (at < fb.draws.size() && at < draw+64 && (fb.draws[at].shaders != shaders || fb.draws[at].size != size)) ++at;
        if (at >= fb.draws.size() || at == draw+64) {
            ++skipped_draws;
            --draw; // after_draw() counts this one, which the recording lacks
            return s;
        }
        draw = at;
        const uint32_t from = pairs.to[draw];
        const gx2::State *result = &s;
        if (from != kNone) {
            const auto &a = fa.draws[from], &b = fb.draws[draw];
            const bool same = a.constants.size() == b.constants.size() &&
                std::ranges::equal(a.constants,b.constants,[](const auto &x, const auto &y) {
                    return x.stage == y.stage && x.slot == y.slot && x.words == y.words;
                });
            for (size_t i = 0; same && i < b.constants.size(); ++i) {
                const auto &c = b.constants[i];
                const uint32_t *p = &fa.words[a.constants[i].at], *q = &fb.words[c.at];
                if (!std::memcmp(p,q,c.words*4)) continue;
                if (result == &s) {
                    state = s;
                    registers = *s.shader_regs;
                    state.shader_regs = &registers;
                    result = &state;
                    ++blended_draws;
                }
                uint32_t *out;
                if (c.slot == 32) {
                    out = alu[c.stage];
                    std::memcpy(out,c.stage ? registers.ps_constants : registers.vs_constants,sizeof alu[0]);
                    (c.stage ? registers.ps_constants : registers.vs_constants) = out;
                    (c.stage ? registers.ps_alu_gen : registers.vs_alu_gen) = ++generation;
                } else {
                    auto &block = (c.stage ? state.pixel_blocks : state.vertex_blocks)[c.slot];
                    block.addr = reserve(c.words*4);
                    block.size = c.words*4;
                    out = reinterpret_cast<uint32_t *>(MEM(block.addr));
                }
                blend_constants(p,q,out,c.words,m.t,!c.stage);
                blended_words += c.words;
            }
        }
        ++blended_frames[frame];
        blend_ns += uint64_t(std::chrono::nanoseconds(std::chrono::steady_clock::now()-start).count());
        return *result;
    }

    std::string name(const char *what, size_t frame) const {
        char file[128];
        std::snprintf(file,sizeof file,"/%s_%04zu.ppm",what,frame);
        return options.directory+file;
    }
    void save(const std::string &path) {
        const auto image = display::flip(&current_process()).images[display::kTv];
        const auto pixels = gx2::renderer().read_image(image);
        if (pixels.empty()) return;
        std::FILE *f = std::fopen(path.c_str(),"wb");
        if (!f) throw std::runtime_error("cannot write "+path);
        std::fprintf(f,"P6\n%u %u\n255\n",image.width,image.height);
        std::vector<uint8_t> rgb;
        rgb.reserve(pixels.size()/4*3);
        for (size_t i = 0; i+3 < pixels.size(); i += 4) rgb.insert(rgb.end(),{pixels[i],pixels[i+1],pixels[i+2]});
        std::fwrite(rgb.data(),1,rgb.size(),f);
        std::fclose(f);
    }

    void report() {
        size_t draws = 0, kinds[5]{}, verts[5]{}, changed = 0, matched_draws = 0, vertex_changed = 0, vertex_textures = 0,
               stream_out = 0, uneven_constants = 0;
        size_t words_changed = 0, words_other = 0;
        // Against the real middle frame: error of the average, relative to how far the word moved.
        size_t triples = 0, chain_same = 0, chained = 0, moved[2]{}, near10[2]{}, near25[2]{}, worse[2]{};
        size_t draw_judged = 0, draw_good = 0, draw_bad = 0, history_draws = 0;
        std::map<uint32_t, size_t> history_targets;
        for (size_t k = 1; k < whole; ++k) {
            const Frame &fa = frames[k-1], &fb = frames[k];
            const auto &m = matched(k-1,k);
            {
                std::unordered_map<uint64_t, int> shaders;
                for (const auto &d : fa.draws) ++shaders[d.shaders];
                size_t missing = 0, new_shader = 0, moved_words = 0;
                for (size_t i = 0; i < fb.draws.size(); ++i) {
                    if (m.to[i] != kNone) {
                        const auto &a = fa.draws[m.to[i]];
                        bool any = false;
                        for (size_t c = 0; c < std::min(a.constants.size(),fb.draws[i].constants.size()); ++c) {
                            const auto &x = a.constants[c], &y = fb.draws[i].constants[c];
                            any |= x.words != y.words || std::memcmp(&fa.words[x.at],&fb.words[y.at],x.words*4);
                        }
                        moved_words += any;
                        continue;
                    }
                    ++missing;
                    new_shader += !shaders.contains(fb.draws[i].shaders);
                    if (k == 20) {
                        size_t same = 0, any = 0;
                        for (const auto &a : fa.draws) {
                            any += a.shaders == fb.draws[i].shaders;
                            same += a.shaders == fb.draws[i].shaders && a.size == fb.draws[i].size;
                        }
                        std::printf("blend:   draw %zu shaders=%04x vertices=%u target=%08x targets=%zu previous: same shaders %zu, and size %zu\n",
                                    i,unsigned(fb.draws[i].shaders & 0xFFFF),fb.draws[i].vertices,
                                    fb.draws[i].targets.empty() ? 0 : fb.draws[i].targets[0],fb.draws[i].targets.size(),any,same);
                    }
                }
                std::printf("blend: frame %zu draws=%zu unmatched=%zu (shaders not in the last frame %zu) changed=%zu scene=%ux%u\n",
                            k,fb.draws.size(),missing,new_shader,moved_words,
                            fb.scene >> 16,fb.scene & 0xFFFF);
            }
            std::set<uint32_t> before, now;
            for (const auto &d : fa.draws) before.insert(d.targets.begin(),d.targets.end());
            for (size_t i = 0; i < fb.draws.size(); ++i) {
                const auto &d = fb.draws[i];
                ++draws;
                ++kinds[m.kind[i]];
                verts[m.kind[i]] += d.vertices;
                vertex_textures += d.vertex_textures;
                stream_out += d.stream_out;
                bool history = false;
                for (uint32_t t : d.textures)
                    if (before.contains(t) && !now.contains(t)) {
                        history = true;
                        ++history_targets[t];
                    }
                history_draws += history;
                now.insert(d.targets.begin(),d.targets.end());
                if (m.to[i] == kNone) continue;
                ++matched_draws;
                const auto &a = fa.draws[m.to[i]];
                vertex_changed += a.vertex_data != d.vertex_data;
                if (a.constants.size() != d.constants.size()) {
                    ++uneven_constants;
                    continue;
                }
                bool any = false;
                for (size_t c = 0; c < d.constants.size(); ++c) {
                    const auto &x = a.constants[c], &y = d.constants[c];
                    if (x.words != y.words) continue;
                    for (uint32_t w = 0; w < x.words; ++w) {
                        const uint32_t p = fa.words[x.at+w], q = fb.words[y.at+w];
                        if (p == q) continue;
                        any = true;
                        ++words_changed;
                        words_other += !plausible(p) || !plausible(q);
                    }
                }
                changed += any;
            }
            if (k < 2) continue;
            const Frame &fz = frames[k-2];
            const auto &prior = matched(k-2,k-1);
            const auto &skip = matched(k-2,k);
            for (size_t i = 0; i < fb.draws.size(); ++i) {
                if (m.to[i] == kNone || prior.to[m.to[i]] == kNone) continue;
                ++chained;
                const uint32_t zi = prior.to[m.to[i]];
                chain_same += skip.to[i] == zi;
                const auto &z = fz.draws[zi], &a = fa.draws[m.to[i]], &d = fb.draws[i];
                if (z.constants.size() != d.constants.size() || a.constants.size() != d.constants.size()) continue;
                ++triples;
                double err = 0, span = 0;
                for (size_t c = 0; c < d.constants.size(); ++c) {
                    const auto &x = z.constants[c], &y = a.constants[c], &w = d.constants[c];
                    if (x.words != w.words || y.words != w.words) continue;
                    for (uint32_t n = 0; n < w.words; ++n) {
                        const uint32_t p = fz.words[x.at+n], r = fa.words[y.at+n], q = fb.words[w.at+n];
                        if (p == q && p == r) continue;
                        if (!plausible(p) || !plausible(q) || !plausible(r)) continue;
                        const double u = std::bit_cast<float>(p), t = std::bit_cast<float>(r), v = std::bit_cast<float>(q);
                        const double range = std::max({u,t,v})-std::min({u,t,v}), e = std::abs((u+v)/2-t);
                        // Changes near the precision of the value itself say nothing.
                        if (range <= 1e-5*(std::abs(u)+std::abs(v))) continue;
                        const unsigned st = w.stage;
                        ++moved[st];
                        near10[st] += e <= 0.1*range;
                        near25[st] += e <= 0.25*range;
                        // The real value is outside the two ends by more than half their range or more.
                        worse[st] += e > 0.75*range;
                        if (!st) {
                            const double scale = 1/(std::abs(u)+std::abs(v)+1e-6);
                            err += e*scale;
                            span += range*scale;
                        }
                    }
                }
                if (span > 0) {
                    ++draw_judged;
                    draw_good += err <= 0.25*span;
                    draw_bad += err > 0.5*span;
                }
            }
        }
        size_t sizes[4]{};
        for (const auto &d : frames[1].draws)
            ++sizes[d.vertex_bytes <= 65536 ? 0 : d.vertex_bytes <= 1u << 20 ? 1 : d.vertex_bytes <= 16u << 20 ? 2 : 3];
        std::printf("blend: largest vertex binding up to 64 KB %zu, 1 MB %zu, 16 MB %zu, more %zu draws\n",sizes[0],sizes[1],sizes[2],sizes[3]);
        const double n = double(std::max<size_t>(draws,1));
        auto pct = [](size_t a, size_t b) { return b ? 100.*double(a)/double(b) : 0.; };
        size_t total_vertices = 0;
        for (size_t v : verts) total_vertices += v;
        std::printf("blend: frames=%zu draws/frame=%.0f\n",whole,n/double(std::max<size_t>(whole-1,1)));
        const char *names[] = {"unmatched","one candidate","several, same count","several, other count","moved buffers"};
        for (int i = 0; i < 5; ++i)
            std::printf("blend: %-22s %6.2f%% of draws %6.2f%% of vertices\n",names[i],pct(kinds[i],draws),pct(verts[i],total_vertices));
        std::printf("blend: of matched draws: constants changed %.2f%%, vertex data changed %.2f%%, different bindings %.2f%%\n",
                    pct(changed,matched_draws),pct(vertex_changed,matched_draws),pct(uneven_constants,matched_draws));
        std::printf("blend: draws with vertex textures %.2f%%, stream out %.2f%%, sampling an older frame's target %.2f%% (%zu targets)\n",
                    pct(vertex_textures,draws),pct(stream_out,draws),pct(history_draws,draws),history_targets.size());
        std::printf("blend: changed words that are not plain floats %.3f%%\n",pct(words_other,words_changed));
        for (int st = 0; st < 2; ++st)
            std::printf("blend: %s words against the real middle: within 10%% of the move %.2f%%, within 25%% %.2f%%, far off %.2f%% (of %zu)\n",
                        st ? "pixel" : "vertex",pct(near10[st],moved[st]),pct(near25[st],moved[st]),pct(worse[st],moved[st]),moved[st]);
        std::printf("blend: moving draws whose vertex constants average well %.2f%%, badly %.2f%% (of %zu)\n",
                    pct(draw_good,draw_judged),pct(draw_bad,draw_judged),draw_judged);
        std::printf("blend: matches that agree across two frames %.2f%%\n",pct(chain_same,chained));
        std::fflush(stdout);
    }
};

Session::Session(Options options) : impl(new Impl) {
    impl->options = std::move(options);
    impl->find_arena();
    session = this;
}
Session::~Session() { session = nullptr; }
unsigned Session::passes() const { return 2+unsigned(impl->options.modes.size()); }
void Session::begin_pass(unsigned pass) {
    impl->pass = pass;
    impl->blend_ns = impl->blended_words = impl->blended_draws = impl->skipped_draws = 0;
    impl->in_scans = false;
    impl->drawn.clear();
    impl->start_frame(0);
}
void Session::set_scan_buffers(std::set<uint32_t> addresses) { impl->scans = std::move(addresses); }
void Session::shown(uint32_t address) {
    const auto it = impl->drawn.find(address);
    if (impl->options.directory.empty() || it == impl->drawn.end()) return;
    const size_t frame = it->second;
    if (impl->pass == 1) impl->save(impl->name("real",frame));
    else if (const auto *m = impl->mode(); m && impl->selected(frame)) {
        char what[64];
        std::snprintf(what,sizeof what,"gap%u_t%.2f",m->gap,m->t);
        impl->save(impl->name(what,frame));
    }
}
void Session::end_pass() {
    if (!impl->pass) {
        // The recording can stop in the middle of a frame.
        if (impl->frames.size() > 2) impl->whole = impl->frames.size()-1;
        const auto start = std::chrono::steady_clock::now();
        for (size_t i = 1; i < impl->whole; ++i) impl->matched(i-1,i);
        std::printf("blend: matching took %.3f ms/frame\n",
                    std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count()/
                    double(std::max<size_t>(impl->whole-1,1)));
        impl->report();
    }
    const double count = double(std::max<size_t>(impl->blended_frames.size(),1));
    impl->blended_frames.clear();
    if (const auto *m = impl->mode())
        std::printf("blend: gap=%u t=%.2f took %.3f ms per blended frame, %zu draws, %.1f KB, %zu draws not in the recording\n",m->gap,m->t,
                    impl->blend_ns/1e6/count,size_t(double(impl->blended_draws)/count),
                    double(impl->blended_words)*4/1024/count,size_t(impl->skipped_draws));
}
const gx2::State &Session::before_draw(const gx2::State &s, uint32_t mode, uint32_t count, uint32_t index, uint32_t instances) {
    impl->current.s = &s;
    impl->current.mode = mode;
    impl->current.count = count;
    impl->current.index = index;
    impl->current.instances = instances;
    impl->current.noted[0] = impl->current.noted[1] = false;
    impl->current.buffers.clear();
    impl->cut(s);
    const auto *m = impl->mode();
    if (m && impl->selected(impl->frame) && impl->frame >= m->gap) return impl->apply(s,*m);
    return s;
}
void Session::after_draw() {
    if (!impl->pass) impl->record();
    ++impl->draw;
}
void Session::note_buffer(uint32_t address, std::span<const uint8_t> bytes) {
    impl->current.buffers.push_back({address,bytes});
}
void Session::note_stage(bool vertex, const gx2::abi::StageCapabilities &caps,
                         std::span<const gx2::abi::TextureUseDesc> textures) {
    impl->current.noted[!vertex] = true;
    impl->current.caps[!vertex] = caps;
    impl->current.textures[!vertex] = 0;
    for (const auto &use : textures) impl->current.textures[!vertex] |= 1u << (use.texture_unit & 15);
}
}
