#include "gx2_vk_debug.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace gx2::vk {
namespace {

constexpr double kMaxIndex = 100000;

std::optional<bool> forced_flag(const char *name) {
    const char *text = std::getenv(name);
    const auto flag = parse_flag(text);
    if (text && *text && !flag) std::fprintf(stderr, "%s=%s ignored: use 1 or 0\n", name, text);
    return flag;
}

const std::optional<bool> &forced_wireframe() {
    static const auto forced = forced_flag("RECOMP_LATTE_WIREFRAME");
    return forced;
}

const std::optional<bool> &forced_fast_cube_maps() {
    static const auto forced = forced_flag("RECOMP_LATTE_FAST_CUBE_MAPS");
    return forced;
}

const std::optional<std::pair<uint32_t, uint32_t>> &forced_range() {
    static const auto forced = [] {
        const char *text = std::getenv("RECOMP_LATTE_MASK_DRAWS");
        const auto range = parse_draw_range(text);
        if (text && *text && !range)
            std::fprintf(stderr, "RECOMP_LATTE_MASK_DRAWS=%s ignored: use <first> or <first>-<last>\n", text);
        return range;
    }();
    return forced;
}

std::atomic<bool> &current_wireframe() {
    static std::atomic<bool> on = forced_wireframe().value_or(false);
    return on;
}

std::atomic<bool> &current_fast_cube_maps() {
    static std::atomic<bool> on = forced_fast_cube_maps().value_or(false);
    return on;
}

struct Mask {
    std::atomic<bool> on{};
    std::atomic<uint32_t> first{}, last{};
};

Mask &current_mask() {
    static Mask mask;
    return mask;
}

uint32_t to_index(double value) {
    return std::isfinite(value) ? uint32_t(std::clamp(std::round(value), 0.0, kMaxIndex)) : 0;
}

} // namespace

std::optional<bool> parse_flag(const char *text) {
    if (!text || !text[0] || text[1]) return {};
    if (text[0] == '1') return true;
    if (text[0] == '0') return false;
    return {};
}

std::optional<std::pair<uint32_t, uint32_t>> parse_draw_range(const char *text) {
    const auto number = [](const char *&at) -> std::optional<unsigned long> {
        if (!std::isdigit(static_cast<unsigned char>(*at))) return {};
        char *end = nullptr;
        const unsigned long value = std::strtoul(at, &end, 10);
        at = end;
        return value <= kMaxIndex ? std::optional(value) : std::nullopt;
    };
    if (!text) return {};
    const auto first = number(text);
    if (!first) return {};
    auto last = first;
    if (*text == '-') last = number(++text);
    if (!last || *text || *first > *last) return {};
    return std::pair{uint32_t(*first), uint32_t(*last)};
}

bool wireframe() { return current_wireframe().load(std::memory_order_relaxed); }

void set_wireframe(double on) {
    if (forced_wireframe()) return;
    current_wireframe().store(on == 1, std::memory_order_relaxed);
}

bool fast_cube_maps() { return current_fast_cube_maps().load(std::memory_order_relaxed); }

void set_fast_cube_maps(double on) {
    if (forced_fast_cube_maps()) return;
    current_fast_cube_maps().store(on == 1, std::memory_order_relaxed);
}

bool draw_masked(uint32_t index) {
    if (const auto &range = forced_range()) return index >= range->first && index <= range->second;
    auto &mask = current_mask();
    return mask.on.load(std::memory_order_relaxed) && index >= mask.first.load(std::memory_order_relaxed) &&
           index <= mask.last.load(std::memory_order_relaxed);
}

void set_mask_draws(double on) { current_mask().on.store(on == 1, std::memory_order_relaxed); }
void set_mask_first(double index) { current_mask().first.store(to_index(index), std::memory_order_relaxed); }
void set_mask_last(double index) { current_mask().last.store(to_index(index), std::memory_order_relaxed); }

} // namespace gx2::vk
