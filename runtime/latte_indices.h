#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace latte {

inline unsigned geometry_arity(unsigned mode) {
    switch (mode) {
    case 1: return 1;
    case 2:
    case 3: return 2;
    case 4:
    case 5:
    case 6: return 3;
    case 10:
    case 11: return 4;
    case 12:
    case 13: return 6;
    default: return 0;
    }
}

// Expand VGT input into complete primitives before dividing the draw between rings.
inline void append_geometry_vertices(const std::vector<uint32_t> &v, unsigned mode, std::vector<uint32_t> &result) {
    unsigned per = geometry_arity(mode);
    if (!per || v.size() < per) return;
    if (mode == 1 || mode == 2 || mode == 4 || mode == 10 || mode == 12) {
        result.insert(result.end(), v.begin(), v.begin() + v.size() / per * per);
        return;
    }
    size_t step = mode == 13 ? 2 : 1;
    result.reserve(((v.size() - per) / step + 1) * per);
    for (size_t i = 0; i + per <= v.size(); i += step) {
        if (mode == 3 || mode == 11) result.insert(result.end(), v.begin() + i, v.begin() + i + per);
        else if (mode == 5) {
            result.push_back(v[0]);
            result.push_back(v[i + 1]);
            result.push_back(v[i + 2]);
        } else if (mode == 6) {
            result.push_back(v[i + (i & 1)]);
            result.push_back(v[i + 1 - (i & 1)]);
            result.push_back(v[i + 2]);
        } else {
            // Each interior edge gets the opposite vertex of its neighbouring triangle.
            size_t previous = i ? i - 2 : 1, next = i + 7 < v.size() ? i + 6 : i + 5;
            if (i & 2) result.insert(result.end(), {v[i], v[i + 3], v[i + 4], v[next], v[i + 2], v[previous]});
            else result.insert(result.end(), {v[i], v[previous], v[i + 2], v[next], v[i + 4], v[i + 3]});
        }
    }
}

inline std::vector<uint32_t> geometry_vertices(const std::vector<uint32_t> &v, unsigned mode) {
    std::vector<uint32_t> result;
    append_geometry_vertices(v, mode, result);
    return result;
}

// Calls run(first, n) for each run of indices between indices equal to `restart`.
template<class Run>
void restart_runs(const std::vector<uint32_t> &raw, bool restart_enabled, uint32_t restart, Run &&run) {
    size_t first = 0;
    for (size_t i = 0; restart_enabled && i < raw.size(); ++i) {
        if (raw[i] != restart) continue;
        run(first, i - first);
        first = i + 1;
    }
    run(first, raw.size() - first);
}

// A restart index ends the primitive in progress, so each run assembles on its own.
inline void restarted_geometry_vertices(const std::vector<uint32_t> &raw, unsigned mode, uint32_t restart,
                                        uint32_t offset, std::vector<uint32_t> &result, std::vector<uint32_t> &run) {
    result.clear();
    restart_runs(raw, true, restart, [&](size_t first, size_t n) {
        run.assign(raw.begin() + first, raw.begin() + first + n);
        for (auto &i : run) i += offset;
        append_geometry_vertices(run, mode, result);
    });
}

inline std::vector<uint32_t> restarted_geometry_vertices(const std::vector<uint32_t> &raw, unsigned mode,
                                                         uint32_t restart, uint32_t offset) {
    std::vector<uint32_t> result, run;
    restarted_geometry_vertices(raw, mode, restart, offset, result, run);
    return result;
}

// The vertices the console streams out, primitive by primitive, for the modes it assembles. An index
// equal to `restart` ends the primitive in progress in every mode, and a loop closes on its segment.
inline unsigned stream_arity(unsigned mode) {
    switch (mode) {
    case 1: return 1;
    case 2:
    case 3:
    case 0x12: return 2;
    case 4:
    case 5:
    case 6:
    case 0x11:
    case 0x13:
    case 0x14: return 3;
    default: return 0;
    }
}

inline void stream_vertices(const std::vector<uint32_t> &raw, unsigned mode, bool restart_enabled, uint32_t restart,
                            uint32_t offset, std::vector<uint32_t> &out) {
    out.clear();
    auto assemble = [&](size_t first, size_t n) {
        auto put = [&](std::initializer_list<size_t> at) {
            for (size_t i : at) out.push_back(raw[first + i] + offset);
        };
        switch (mode) {
        case 1:
            for (size_t i = 0; i < n; ++i) put({i});
            break;
        case 2:
            for (size_t i = 0; i + 1 < n; i += 2) put({i, i + 1});
            break;
        case 3:
            for (size_t i = 0; i + 1 < n; ++i) put({i, i + 1});
            break;
        case 0x12:
            if (n < 2) break;
            for (size_t i = 0; i + 1 < n; ++i) put({i, i + 1});
            put({n - 1, 0});
            break;
        case 4:
        case 0x11:
            for (size_t i = 0; i + 2 < n; i += 3) put({i, i + 1, i + 2});
            break;
        case 5:
            for (size_t i = 1; i + 1 < n; ++i) put({0, i, i + 1});
            break;
        case 6:
            for (size_t i = 0; i + 2 < n; ++i) put({i + (i & 1), i + 1 - (i & 1), i + 2});
            break;
        case 0x13:
            for (size_t i = 0; i + 3 < n; i += 4) put({i, i + 1, i + 3, i + 1, i + 2, i + 3});
            break;
        case 0x14:
            for (size_t i = 0; i + 3 < n; i += 2) put({i, i + 1, i + 3, i + 2, i, i + 3});
            break;
        }
    };
    restart_runs(raw, restart_enabled, restart, assemble);
}

inline std::vector<uint32_t> stream_vertices(const std::vector<uint32_t> &raw, unsigned mode, bool restart_enabled,
                                             uint32_t restart, uint32_t offset) {
    std::vector<uint32_t> out;
    stream_vertices(raw, mode, restart_enabled, restart, offset, out);
    return out;
}

struct IndexScratch {
    std::vector<uint32_t> converted, run, restarted;
};

// A list advances four vertices and a strip shares two. Rotate each quad so
// both triangles start with its provoking vertex.
inline void expand_quads(std::vector<uint32_t> &triangles, size_t count, bool strip, bool last, auto vertex) {
    const size_t stride = strip ? 2 : 4;
    triangles.resize(count < 4 ? 0 : ((count - 4) / stride + 1) * 6);
    auto out = triangles.begin();
    const unsigned p = last ? (strip ? 2 : 3) : 0;
    const unsigned p1 = (p + 1) & 3, p2 = (p + 2) & 3, p3 = (p + 3) & 3;
    for (size_t i = 0; i + 3 < count; i += stride) {
        const size_t q[4] = {i, i + 1, i + (strip ? 3 : 2), i + (strip ? 2 : 3)};
        const uint32_t a = vertex(q[p]), b = vertex(q[p1]), c = vertex(q[p2]), d = vertex(q[p3]);
        *out++ = a;
        *out++ = b;
        *out++ = c;
        *out++ = a;
        *out++ = c;
        *out++ = d;
    }
}

// Return the largest input vertex, including the tail of an incomplete quad.
inline uint32_t assemble_auto_quads(std::vector<uint32_t> &indices, uint32_t count, uint32_t offset, bool strip,
                                    bool last) {
    expand_quads(indices, count, strip, last, [offset](size_t i) { return offset + uint32_t(i); });
    // A wrapping sequence passes through UINT32_MAX before it reaches the end.
    const uint32_t end = offset + count - 1;
    return end < offset ? UINT32_MAX : end;
}

// Rotate triangles without changing their winding to put the flat vertex first.
inline uint32_t assemble_indices(std::vector<uint32_t> &indices, uint32_t mode, bool last, IndexScratch &scratch) {
    size_t count = indices.size();
    if (mode == 0x12 && !last) {
        if (count > 1) indices.push_back(indices.front());
        return 3;
    }
    if (mode == 2 && last) {
        for (size_t i = 0; i + 1 < count; i += 2) std::swap(indices[i], indices[i + 1]);
        return 2;
    }
    if ((mode == 3 || mode == 0x12) && last) {
        auto &lines = scratch.converted;
        lines.clear();
        if (count > 1) lines.reserve((count - 1 + (mode == 0x12 ? 1 : 0)) * 2);
        for (size_t i = 1; i < count; i++) {
            lines.push_back(indices[i]);
            lines.push_back(indices[i - 1]);
        }
        if (mode == 0x12 && count > 1) {
            lines.push_back(indices.front());
            lines.push_back(indices.back());
        }
        indices.swap(lines);
        return 2;
    }
    if (mode == 4 && last) {
        for (size_t i = 0; i + 2 < count; i += 3) {
            uint32_t a = indices[i], b = indices[i + 1], c = indices[i + 2];
            indices[i] = c;
            indices[i + 1] = a;
            indices[i + 2] = b;
        }
        return 4;
    }
    if (mode != 5 && mode != 0x13 && mode != 0x14 && mode != 0x15 && !(mode == 6 && last)) return mode;
    auto &triangles = scratch.converted;
    if (mode == 0x13 || mode == 0x14) {
        expand_quads(triangles, count, mode == 0x14, last, [&](size_t i) { return indices[i]; });
        indices.swap(triangles);
        return 4;
    }
    triangles.resize(count < 3 ? 0 : (count - 2) * 3);
    auto out = triangles.begin();
    auto tri = [&](size_t a, size_t b, size_t c) {
        *out++ = indices[a];
        *out++ = indices[b];
        *out++ = indices[c];
    };
    if (mode == 5 || mode == 0x15) {
        for (size_t i = 1; i + 1 < count; i++) {
            if (mode == 5 && !last) tri(i, i + 1, 0);
            else if (mode == 5) tri(i + 1, 0, i);
            else if (last) tri(count - 1, i - 1, i);
            else tri(0, i, i + 1);
        }
    } else {
        for (size_t i = 0; i + 2 < count; i++) tri(i + 2, i + (i & 1), i + 1 - (i & 1));
    }
    indices.swap(triangles);
    return 4;
}

inline uint32_t assemble_indices(std::vector<uint32_t> &indices, uint32_t mode, bool last) {
    IndexScratch scratch;
    return assemble_indices(indices, mode, last, scratch);
}

// Assembles each run between restart indices on its own, as a list topology so runs concatenate.
// host_last tells the host's provoking vertex, which picks the order of strip triangles.
inline uint32_t assemble_restarted_indices(std::vector<uint32_t> &indices, uint32_t mode, bool last, bool host_last,
                                           uint32_t restart, uint32_t offset, IndexScratch &scratch) {
    auto &out = scratch.restarted;
    auto &run = scratch.run;
    out.clear();
    uint32_t primitive = mode;
    restart_runs(indices, true, restart, [&](size_t first, size_t n) {
        run.assign(indices.begin() + first, indices.begin() + first + n);
        for (auto &i : run) i += offset;
        primitive = assemble_indices(run, mode, last, scratch);
        if (primitive == 3) {
            for (size_t i = 0; i + 1 < run.size(); ++i) out.insert(out.end(), {run[i], run[i + 1]});
        } else if (primitive == 6) {
            // Vulkan's strip order for the provoking vertex mode, which keeps every triangle's winding.
            for (size_t i = 0; i + 2 < run.size(); ++i) {
                if (host_last) out.insert(out.end(), {run[i + (i & 1)], run[i + 1 - (i & 1)], run[i + 2]});
                else out.insert(out.end(), {run[i], run[i + 1 + (i & 1)], run[i + 2 - (i & 1)]});
            }
        } else {
            const size_t per = primitive == 4 ? 3 : primitive;
            out.insert(out.end(), run.begin(), run.begin() + run.size() / per * per);
        }
    });
    indices.swap(out);
    return primitive == 3 ? 2 : primitive == 6 ? 4 : primitive;
}

inline uint32_t assemble_restarted_indices(std::vector<uint32_t> &indices, uint32_t mode, bool last, bool host_last,
                                           uint32_t restart, uint32_t offset) {
    IndexScratch scratch;
    return assemble_restarted_indices(indices, mode, last, host_last, restart, offset, scratch);
}
}
