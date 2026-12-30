// The renderer's CPU cost per draw, the plan that orders a submission, and texture tiling and upload. It takes the
// guest state, shaders and helpers of latte_gpu_test. That file only compiles with its hooks around Vulkan calls, so
// each draw also pays for a few counters.
#define main latte_gpu_test_main
#include "../latte_gpu_test.cpp"
#undef main
#include "bench.h"
#include "gx2_vk_plan.h"

// Only the pipeline cache tests that main would start need these.
void check_pipeline_archive(gx2::vk::Device &) { std::abort(); }
void check_archive_size(gx2::vk::Device &) { std::abort(); }
void check_binding_reuse(gx2::vk::Device &) { std::abort(); }

namespace {
int samples_wanted;

// Times work() after two passes to warm up. prepare and verify are not timed. verify returns what the pass left
// behind, and one pass that differs from expected stays in the report.
template<class Prepare, class Work, class Verify>
void measure(const char *name, const char *operation, double operations, const std::string &expected, Prepare prepare,
             Work work, Verify verify) {
    std::vector<double> samples;
    std::string check = expected;
    for (int n = -2; n < samples_wanted; n++) {
        prepare();
        const uint64_t start = bench::now_ns();
        work();
        const uint64_t took = bench::now_ns() - start;
        if (n >= 0) samples.push_back(double(took) / operations);
        if (const std::string result = verify(); result != expected) check = result;
    }
    bench::report(name, operation, samples, check, expected);
}

// Alternate two lists that set resources, samplers and constants before a draw.
// Consume the registers here so this measures command processing without Vulkan draw work.
void display_lists() {
    constexpr uint32_t base = 0x40000, ring = 0x3000, count = 2048;
    for (uint32_t i = 0; i < 2; ++i) {
        const uint32_t n = i + 1, address = base + i * 4096;
        const uint32_t list[] = {
            0xC0076D00, 0,          1,          2, 3,  4,  5,  6,  n,          0xC0036E00, 0,          7, n,
            8,          0xC0076D00, 7,          9, 10, 11, 12, 13, 14,         15,         0xC0036E00, 3, 16,
            17,         18,         0xC0046A00, 0, n,  0,  0,  0,  0xC0012D00, 3,          2,
        };
        for (unsigned j = 0; j < std::size(list); ++j) st32(address + 4 * j, list[j]);
        for (unsigned j = i; j < count; j += 2) {
            st32(ring + 16 * j, 0xC0023200);
            st32(ring + 16 * j + 4, address);
            st32(ring + 16 * j + 8, 0);
            st32(ring + 16 * j + 12, std::size(list));
        }
    }
    gx2::GuestPageTable pages;
    gx2::WriteTracker writes(ram, &pages);
    gx2::RenderLock lock;
    auto tracker = std::make_shared<gx2::DisplayListTracker>(pages, writes, lock);
    // Each list contributes three copies of n and a vertex count of three, hence 6 then 9.
    static uint64_t sum;
    latte::Processor cp(
        mapped_memory, [] { return uint64_t(0); },
        [](latte::Processor &p) {
            sum += p.resource(0)[6] + p.sampler(0)[1] + p.alu_constants(false)[0] + p.last_draw.count;
        });
    cp.set_display_list_tracker(tracker);
    auto prepare = [&] {
        sum = 0;
        uint64_t stamp;
        if (!cp.submit({ram + ring, count * 16}, 0x20200000, stamp))
            throw std::runtime_error("display list submission failed");
    };
    auto run = [&] {
        if (cp.run(65536) != latte::Result::Idle) throw std::runtime_error("display list did not finish");
    };
    prepare();
    run();
    const bool compiled = cp.display_list_hits() != 0;
    uint64_t hits = 0, draws = 0, generation = 0;
    measure(
        compiled ? "gpu.display_list_compiled" : "gpu.display_list_interpreted", "list", count,
        std::to_string(count / 2 * (6 + 9)),
        [&] {
            prepare();
            hits = cp.display_list_hits();
            draws = cp.draws;
            generation = cp.dirty.alu_gen[1];
        },
        run,
        [&] {
            if (cp.draws - draws != count || cp.dirty.alu_gen[1] - generation != count ||
                cp.display_list_hits() - hits != (compiled ? count : 0))
                return std::string("wrong work");
            return std::to_string(sum);
        });
}

// A long list shares its first page with frequently updated data. Once the
// page is disarmed, the processor checks the list itself for guest edits.
void long_display_list() {
    constexpr uint32_t base = 0x28004, ring = 0x3000, count = 256, words = 128;
    static_assert(base + 4 * count * words <= sizeof low_ram);
    for (unsigned i = 0; i < count; ++i) {
        const uint32_t at = base + 4 * words * i;
        st32(at, 0xC07B6A00);
        st32(at + 4, 0);
        for (unsigned j = 0; j < 123; ++j) st32(at + 8 + 4 * j, i + j);
        st32(at + 4 * 125, 0xC0012D00);
        st32(at + 4 * 126, i + 1);
        st32(at + 4 * 127, 2);
    }
    st32(ring, 0xC0023200);
    st32(ring + 4, base);
    st32(ring + 8, 0);
    st32(ring + 12, count * words);
    gx2::GuestPageTable pages;
    gx2::WriteTracker writes(ram, &pages);
    gx2::RenderLock lock;
    auto tracker = std::make_shared<gx2::DisplayListTracker>(pages, writes, lock);
    static uint64_t sum;
    latte::Processor cp(
        mapped_memory, [] { return uint64_t(0); },
        [](latte::Processor &p) {
            sum += p.alu_constants(false)[0] + p.alu_constants(false)[122] + p.last_draw.count;
        });
    cp.set_display_list_tracker(tracker);
    uint64_t hits, draws;
    auto prepare = [&] {
        sum = 0;
        hits = cp.display_list_hits();
        draws = cp.draws;
        uint64_t stamp;
        if (!cp.submit({ram + ring, 16}, 0x20200000, stamp)) throw std::runtime_error("long list submission failed");
    };
    auto run = [&] {
        if (cp.run(65536) != latte::Result::Idle) throw std::runtime_error("long list did not finish");
    };
    for (unsigned i = 0; i < 4; ++i) {
        if (i >= 2) {
            writes.set_frame(i);
            st32(base - 4, i);
        }
        prepare();
        run();
    }
    const bool compiled = cp.display_list_hits() != 0;
    const bool hot = compiled && !pages.range_has_armed_static(base, 4);
    const char *name = hot        ? "gpu.display_list_hot"
                       : compiled ? "gpu.display_list_long"
                                  : "gpu.display_list_long_interpreted";
    // Draw i contributes i, i+122 and i+1.
    measure(name, "draw", count, std::to_string(3 * count * (count - 1) / 2 + 123 * count), prepare, run, [&] {
        if (cp.draws - draws != count || cp.display_list_hits() - hits != unsigned(compiled))
            return std::string("wrong work");
        return std::to_string(sum);
    });
}

// Cache reads verify complete shader modules before passing them to the driver.
void shader_digest() {
    std::vector<uint32_t> words(16384);
    for (uint32_t i = 0; i < words.size(); ++i) words[i] = i * 0x9E3779B9u;
    std::array<uint32_t, 8> hash{};
    measure(
        "gpu.shader_cache_digest", "64 KiB", 1, "924774868b6702ab7f72cbaf6e90465baa446dd9e301b087b13b5eab8406b8f4",
        [] {}, [&] { hash = gx2::hash_spirv_words(words); },
        [&] {
            std::string result;
            for (size_t i = 0; i < hash.size(); i += 2) result += bench::hex((uint64_t(hash[i]) << 32) | hash[i + 1]);
            return result;
        });
}

enum class VertexChange { None, Buffer, TrackedBuffer, Base, Count, Quads };

// Draws that each add 1/255 to the red of the target they cover, so a target counts its draws.
template<VertexChange Change = VertexChange::None>
void draws(const char *name, unsigned targets) {
    using namespace gx2::vk;
    constexpr unsigned count = Change == VertexChange::Quads ? 16 : 240;
    auto &device = display::open_vulkan().device;
    Recorder recorder(device);
    Resources resources(device, recorder);
    Raster raster(device, recorder, resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    // Alternate full-screen and left-half triangles with the same fetch layout.
    constexpr uint32_t left = positions + 32;
    if constexpr (Change != VertexChange::None) {
        write_floats(left, {0, -1, 0, 3, -4, -1});
        state.program_gen = state.targets_gen = state.draw_state_gen = 1;
    }
    if constexpr (Change == VertexChange::Base) state.attrib_buffers[0] = {positions, left - positions + 24, 8};
    if constexpr (Change == VertexChange::Count) write_floats(left + 32, {0, -1, 0, 3, -4, -1, 0, -1, 4, -1, 0, 3});
    unsigned quad = 0;
    if constexpr (Change == VertexChange::Quads) {
        // A fresh index buffer for each draw. Every window includes one full-screen
        // quad and 1023 degenerate ones, so only that quad can contribute a pixel.
        constexpr uint32_t base = 0x20000;
        assert((samples_wanted + 2) * count <= 1024);
        std::memset(ram + base, 0, 8192 * 8);
        write_floats(base + 4092 * 8, {-1, -1, 1, -1, 1, 1, -1, 1});
        state.attrib_buffers[0] = {base, 8192 * 8, 8};
    }
    if constexpr (Change != VertexChange::None && Change != VertexChange::Buffer) {
        state.vbs_gen = 1;
        for (unsigned st = 0; st < 2; ++st) state.textures_gen[st] = state.samplers_gen[st] = 1;
    }
    // MOV R0, C0 and export it, as blend_switch does.
    gpu_word(ps, 2);
    gpu_word(ps + 4, (8u << 26) | (3 << 18));
    gpu_word(ps + 8, 0);
    gpu_word(ps + 12, (0x28u << 23) | (1u << 21) | 0x688);
    for (uint32_t i = 0; i < 4; ++i) {
        gpu_word(ps + 16 + 8 * i, 256 | (i << 10) | (i == 3 ? 1u << 31 : 0));
        gpu_word(ps + 20 + 8 * i, (0x19 << 7) | (1 << 4) | (i << 29));
    }
    regs.ps_size = 48;
    uint32_t pixel[1024]{std::bit_cast<uint32_t>(1 / 255.f)};
    regs.ps_constants = pixel;
    ++regs.ps_alu_gen;
    state.blend[0] = {.color_src = 1, .color_dst = 1, .color_op = 0};
    state.blend_enable_mask = 1;
    std::vector<gx2::Surface> surfaces;
    for (unsigned i = 0; i < targets; ++i) surfaces.push_back(fixture_surface(target + 0x4000 * i));
    std::string expected;
    for (unsigned i = 0; i < targets; ++i) expected += std::to_string(count / targets) + "/";
    measure(
        name, "draw", count, expected,
        [&] {
            for (const auto &surface : surfaces) recorder.clear(resources.color(surface).image, {0, 0, 0, 0});
            recorder.finish(true);
        },
        [&] {
            resources.begin_batch();
            for (unsigned i = 0; i < count; ++i) {
                state.color_buffers[0].surface = surfaces[i % targets];
                if constexpr (Change == VertexChange::Buffer || Change == VertexChange::TrackedBuffer) {
                    state.attrib_buffers[0] = {i & 1 ? left : positions, 24, 8};
                    ++state.vbs_gen;
                }
                if constexpr (Change == VertexChange::Base) regs.base_vertex = i & 1 ? (left - positions) / 8 : 0;
                unsigned vertices = 3;
                if constexpr (Change == VertexChange::Count) {
                    // The six-vertex buffer covers both halves with one triangle each.
                    if (!(i & 1)) vertices = 6;
                    state.attrib_buffers[0] = {i & 1 ? left : left + 32, vertices * 8, 8};
                    ++state.vbs_gen;
                }
                if constexpr (Change == VertexChange::Quads) raster.draw(state, 0x13, 4096, 0, 0, 4 * quad++, 1);
                else raster.draw(state, 4, vertices, 0, 0, 0, 1);
            }
            raster.flush();
            resources.end_batch();
        },
        [&] {
            std::string drawn;
            for (const auto &surface : surfaces) {
                const auto pixels = recorder.readback(resources.drawn_color(surface));
                bool same = pixels.size() == 32 * 32 * 4;
                for (size_t i = 0; i < pixels.size(); ++i) {
                    constexpr bool half = Change != VertexChange::None && Change != VertexChange::Quads;
                    const auto red = half && (i / 4) % 32 >= 16 ? count / 2 : pixels[0];
                    same &= pixels[i] == (i % 4 ? 0 : red);
                }
                drawn += (same ? std::to_string(pixels[0]) : "uneven") + "/";
            }
            return drawn;
        });
}

// Checks step contents, draw boundaries and crop order outside the timed loop.
std::string check_plan(const gx2::vk::Plan &plan, unsigned draw_count, unsigned crop_count, bool independent) {
    using Kind = gx2::vk::PlanStep::Kind;
    if (plan.crop_order.size() != crop_count || plan.boundary.size() != crop_count) return "bad crop arrays";
    for (unsigned i = 0; i < crop_count; ++i) {
        if (plan.crop_order[i] != i) return "bad crop order at " + std::to_string(i);
        const size_t want_boundary = independent ? 0 : 4 * i + 4;
        if (plan.boundary[i] != want_boundary) return "bad boundary at " + std::to_string(i);
    }
    if (independent) {
        if (plan.steps.size() != 2) return "bad step count " + std::to_string(plan.steps.size());
        const auto &crops_step = plan.steps[0], &draws_step = plan.steps[1];
        if (crops_step.kind != Kind::Crops || crops_step.first != 0 || crops_step.count != crop_count)
            return "bad crops step";
        if (draws_step.kind != Kind::Draws || draws_step.first != 0 || draws_step.count != draw_count ||
            draws_step.attachment_idx != 0)
            return "bad draws step";
    } else {
        if (plan.steps.size() != 2 * crop_count) return "bad step count " + std::to_string(plan.steps.size());
        for (unsigned i = 0; i < crop_count; ++i) {
            const auto &draws_step = plan.steps[2 * i], &crop_step = plan.steps[2 * i + 1];
            if (draws_step.kind != Kind::Draws || draws_step.first != 4 * i || draws_step.count != 4 ||
                draws_step.attachment_idx != 0)
                return "bad draws step at " + std::to_string(i);
            if (crop_step.kind != Kind::Crops || crop_step.first != i || crop_step.count != 1)
                return "bad crop step at " + std::to_string(i);
        }
    }
    return "";
}

// Sample the latest draw both with and without older overlapping targets.
// A draw to another address can change which view to use in the overlap case.
template<bool Overlap>
void sample_targets(const char *name) {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder recorder(device);
    Resources resources(device, recorder);
    constexpr unsigned count = 8, rounds = 256;
    std::array<gx2::Texture, count> textures{};
    std::array<ImagePtr, count> newest;
    for (unsigned i = 0; i < count; ++i) {
        const uint32_t base = 0x400000 + i * 0x2000;
        for (unsigned j = Overlap ? 8 : 1; j--;) {
            const auto s = fixture_surface(base + j * 0x100);
            newest[i] = resources.color(s).image;
            recorder.clear(newest[i], {j ? 0.f : 1.f, 0, 0, 1});
            resources.written(s);
        }
        textures[i].surface = fixture_surface(base);
        textures[i].view_num_mips = textures[i].view_num_slices = 1;
    }
    recorder.finish(true);
    bool valid;
    measure(
        name, "sample", count * rounds, "latest target", [&] { valid = true; },
        [&] {
            for (unsigned r = 0; r < rounds; ++r)
                for (unsigned i = 0; i < count; ++i) {
                    const auto view = resources.sample_fast(textures[i]);
                    valid &= view.image() == newest[i].get() && view.view && view.reusable == !Overlap;
                }
        },
        [&] { return valid ? "latest target" : "wrong target or reuse"; });
}

// 256 draws to one target with a copy after every fourth. Independent copies all move to the front, and copies of
// what was just drawn all stay.
void plans(const char *name, bool independent) {
    using namespace gx2::vk;
    constexpr unsigned draw_count = 256, crop_count = 64, repeats = 100;
    static int images[2 + crop_count];
    const PlanAccess target_image[] = {&images[0]}, texture[] = {&images[1]};
    const std::vector<PlanDraw> planned(draw_count, {0, target_image, texture});
    std::vector<PlanCrop> crops;
    for (unsigned i = 0; i < crop_count; ++i)
        crops.push_back({4 * i + 4, independent ? texture[0] : target_image[0], &images[2 + i]});
    Plan plan;
    uint64_t steps = 0;
    measure(
        name, "plan of 256 draws", repeats, std::to_string((independent ? 2 : 2 * crop_count) * repeats) + " steps",
        [&] { steps = 0; },
        [&] {
            for (unsigned i = 0; i < repeats; ++i) {
                plan_submission(planned, crops, plan);
                steps += plan.steps.size();
            }
        },
        [&] {
            if (const std::string bad = check_plan(plan, draw_count, crop_count, independent); !bad.empty()) return bad;
            return std::to_string(steps) + " steps";
        });
}

// A quad list with the last vertex provoking both of its triangles.
void assemble_quads() {
    constexpr uint32_t count = 4096;
    std::vector<uint32_t> input(4 * count), expected, indices;
    for (uint32_t i = 0; i < input.size(); ++i) input[i] = i * 73 % 16381;
    for (uint32_t i = 0; i < input.size(); i += 4)
        for (unsigned j : {3, 0, 1, 3, 1, 2}) expected.push_back(input[i + j]);
    latte::IndexScratch scratch;
    uint32_t primitive{};
    measure(
        "gpu.assemble_quads", "quad", count, "8192 triangles", [&] { indices = input; },
        [&] { primitive = latte::assemble_indices(indices, 0x13, true, scratch); },
        [&] { return primitive == 4 && indices == expected ? "8192 triangles" : "wrong indices"; });
}

gx2::Surface volume(uint32_t mode) {
    // RGBA8, 4 MiB.
    return console_volume({0x1a, mode, 256, 256, 16, 1, 0, 0x300, 0, 0}, ram, 0x20000000);
}

// The tiled bytes read as the console does, one element at a time.
std::string console_digests(uint32_t mode) {
    unsigned right = 0, cases = 0;
    for (const auto &c : kConsoleTiling) {
        if (c.tile_mode != mode) continue;
        const auto s = console_volume(c, ram, 0x20000000);
        std::vector<uint8_t> texels;
        for (uint32_t slice = 0; slice < c.depth >> c.level; ++slice) {
            uint32_t width, height;
            const auto rows = gx2::read_level(s, c.level, slice, width, height);
            texels.insert(texels.end(), rows.begin(), rows.end());
        }
        ++cases;
        right += fnv1a(texels) == c.digest;
    }
    return right == cases && cases ? "console layout" : "not the console's layout";
}

std::vector<uint8_t> all_slices(const gx2::Surface &s) {
    std::vector<uint8_t> texels;
    texels.reserve(s.image_size);
    for (uint32_t slice = 0; slice < s.depth; ++slice) {
        uint32_t width, height;
        const auto rows = gx2::read_level(s, 0, slice, width, height);
        texels.insert(texels.end(), rows.begin(), rows.end());
    }
    return texels;
}

void volumes(uint32_t mode) {
    const std::string layout = console_digests(mode), suffix = std::to_string(mode);
    auto s = volume(mode);
    const double mib = double(s.width) * s.height * s.depth * 4 / (1 << 20);
    // Texels that differ from each other, stored tiled.
    std::vector<std::vector<uint8_t>> slices;
    uint32_t value = 0;
    for (uint32_t slice = 0; slice < s.depth; ++slice) {
        std::vector<uint8_t> rows(s.width * s.height * 4);
        for (size_t i = 0; i < rows.size(); i += 4) {
            value = value * 0x19660D + 0x3C6EF35F;
            std::memcpy(&rows[i], &value, 4);
        }
        slices.push_back(std::move(rows));
    }
    std::vector<uint8_t> linear;
    for (const auto &rows : slices) linear.insert(linear.end(), rows.begin(), rows.end());
    const std::string expected = "console layout " + bench::hex(fnv1a(linear));
    const auto clear = [&] { std::memset(ram + s.image, 0, s.image_size); };
    measure(("gpu.tile_cpu_mode" + suffix).c_str(), "MiB", mib, expected, clear,
            [&] {
                for (uint32_t slice = 0; slice < s.depth; ++slice) gx2::write_level(s, 0, slice, slices[slice]);
            },
            [&] { return layout + " " + bench::hex(fnv1a(all_slices(s))); });
    std::vector<uint8_t> read;
    measure(("gpu.detile_cpu_mode" + suffix).c_str(), "MiB", mib, expected, [] {}, [&] { read = all_slices(s); },
            [&] { return layout + " " + bench::hex(fnv1a(read)); });

    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder recorder(device);
    Resources resources(device, recorder);
    gx2::Texture texture{};
    texture.surface = s;
    texture.view_num_mips = texture.view_num_slices = 1;
    ImagePtr image;
    // Slices of a volume are read back through a plane of their own.
    const auto plane = std::make_shared<Image>(device, VkExtent2D{s.width, s.height});
    const auto read_slice = [&](uint32_t slice) {
        constexpr auto color = VK_IMAGE_ASPECT_COLOR_BIT;
        constexpr auto from = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        recorder.image_access(image, {color, 0, 1, 0, 1}, from, VK_PIPELINE_STAGE_2_COPY_BIT,
                              VK_ACCESS_2_TRANSFER_READ_BIT);
        recorder.image_access(plane, {color, 0, 1, 0, 1}, to, VK_PIPELINE_STAGE_2_COPY_BIT,
                              VK_ACCESS_2_TRANSFER_WRITE_BIT);
        const VkImageCopy copy{{color, 0, 0, 1}, {0, 0, int32_t(slice)}, {color, 0, 0, 1}, {}, {s.width, s.height, 1}};
        vkCmdCopyImage(recorder.commands(), image->handle, from, plane->handle, to, 1, &copy);
        return recorder.readback(plane);
    };
    uint8_t flip = 0;
    std::string uploaded;
    // Each pass changes the first byte, or the texture would still be up to date.
    measure(("gpu.upload_mode" + suffix).c_str(), "MiB", mib, "every texel",
            [&] {
                slices[0][0] = ++flip;
                gx2::write_level(s, 0, 0, slices[0]);
            },
            [&] {
                resources.invalidate(s.image, s.image_size);
                image = resources.sample(texture).image;
                recorder.finish(true);
            },
            [&] {
                for (uint32_t slice = 0; slice < s.depth; ++slice)
                    if (read_slice(slice) != slices[slice]) return "slice " + std::to_string(slice) + " differs";
                return std::string("every texel");
            });
}

bool has_device() {
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    info.pApplicationInfo = &app;
    VkInstance instance{};
    if (vkCreateInstance(&info, nullptr, &instance) != VK_SUCCESS) return false;
    uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance, &count, nullptr);
    vkDestroyInstance(instance, nullptr);
    return count;
}
} // namespace

int main(int argc, char **argv) {
    if (!has_device()) {
        std::fputs("gpu_bench: no Vulkan device\n", stderr);
        return 77;
    }
    samples_wanted = bench::quick(argc, argv) ? 3 : 40;
    setenv("RECOMP_LATTE_SYNC_SHADERS", "1", 1);
    setenv("RECOMP_LATTE_CACHE_DIR", "", 1);
    ram = static_cast<uint8_t *>(
        mmap(nullptr, uint64_t{1} << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
    if (ram == MAP_FAILED) return 1;
    Process process;
    process.mem = ram;
    procs.push_back(&process);
    std::thread render([&] {
        ProcessScope scope(&process);
        // The vertex and fetch shader and the triangle that latte_gpu_test's main sets up.
        gpu_word(vs + 4, 0x13u << 23);
        gpu_word(vs + 8, 60 | 1 << 13 | 1 << 15);
        gpu_word(vs + 12, (0x28u << 23) | (1u << 21) | 1 << 3 | 4 << 6 | 5 << 9);
        gpu_word(fs, 2);
        gpu_word(fs + 4, (2u << 23) | (1u << 21));
        gpu_word(fs + 16, 160 << 8);
        gpu_word(fs + 20, (0x1Eu << 22) | 1 << 12 | 4 << 15 | 5 << 18);
        gpu_word(fs + 24, 2u << 16);
        unsigned n = 0;
        for (float pos : {-1.f, -1.f, 3.f, -1.f, -1.f, 3.f}) st32(positions + 4 * n++, std::bit_cast<uint32_t>(pos));
        display_lists();
        long_display_list();
        shader_digest();
        assemble_quads();
        draws("gpu.draw", 1);
        draws("gpu.draw_target_switch", 2);
        draws<VertexChange::Buffer>("gpu.draw_vertex_switch", 1);
        draws<VertexChange::TrackedBuffer>("gpu.draw_tracked_vertex_switch", 1);
        draws<VertexChange::Base>("gpu.draw_base_vertex", 1);
        draws<VertexChange::Count>("gpu.draw_auto_index_count", 1);
        draws<VertexChange::Quads>("gpu.draw_auto_quads", 1);
        sample_targets<true>("gpu.sample_overlapping_targets");
        sample_targets<false>("gpu.sample_cached_target");
        plans("gpu.plan_independent", true);
        plans("gpu.plan_dependent", false);
        for (uint32_t mode : {3u, 4u, 7u}) volumes(mode);
        display::quit(0);
    });
    const int status = display::run();
    render.join();
    gx2::shutdown_renderer(gpu);
    display::close();
    const bool validation_ok = display::validation_results().clean();
    if (!validation_ok) fprintf(stderr, "gpu_bench: Vulkan validation reported errors\n");
    return status || bench::failed || !validation_ok;
}
