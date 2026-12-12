#pragma once
#include <cstdint>
#include <optional>
#include <utility>

// Debug views and opt-in hacks of the renderer, off by default. The environment variables override the
// host's settings.
namespace gx2::vk {

// Triangles drawn as lines: RECOMP_LATTE_WIREFRAME=1, else the last set_wireframe. Any thread; draws from
// then on take it up. Devices without fillModeNonSolid ignore it.
bool wireframe();
void set_wireframe(double on);
// "1" or "0"; nothing for anything else.
std::optional<bool> parse_flag(const char *text);

// Whether the frame's draw of this index (from 0, in the order the frame stats count them) has its color
// writes masked. The draw still runs, so depth, stencil and queries behave as before and only its color
// is missing. RECOMP_LATTE_MASK_DRAWS=<first>[-<last>], else the last set_mask_*.
bool draw_masked(uint32_t index);
void set_mask_draws(double on);
void set_mask_first(double index);
void set_mask_last(double index);
// "<first>" or "<first>-<last>", with first no more than last; nothing for anything else.
std::optional<std::pair<uint32_t, uint32_t>> parse_draw_range(const char *text);

// Hack, may break games: a cube map level whose faces a render target drew is copied from the target on
// the GPU even when some faces were already written back to guest memory, instead of reading the target
// back and uploading the whole cube again. Faces that changed in guest memory without the renderer
// noticing show the target's older pixels. RECOMP_LATTE_FAST_CUBE_MAPS=1 or 0, else the last
// set_fast_cube_maps. Takes effect the next time a cube map is rebuilt.
bool fast_cube_maps();
void set_fast_cube_maps(double on);

} // namespace gx2::vk
