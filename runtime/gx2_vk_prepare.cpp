// cafe --prepare-shaders: compiles a title's shaders from its installed files.
#include "gx2.h"
#include "gx2_vk_debug.h"
#include "gx2_vk_prepared.h"
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>

namespace {
std::atomic<bool> stop{};
static_assert(std::atomic<bool>::is_always_lock_free);

gx2::ShaderProgress report(const char *step) {
    return [step, next = std::chrono::steady_clock::time_point{}](uint64_t done, uint64_t total) mutable {
        const auto now = std::chrono::steady_clock::now();
        if (done != total && now < next) return;
        next = now + std::chrono::milliseconds(500);
        std::printf("%s %llu/%llu\n", step, (unsigned long long)done, (unsigned long long)total);
        std::fflush(stdout);
    };
}

int finish(const gx2::vk::PrepareResult &result) {
    for (const auto &[error, count] : result.errors)
        std::fprintf(stderr, "%llu failed: %s\n", (unsigned long long)count, error.c_str());
    std::printf("%s: %llu of %llu done, %llu new stages, %llu too large, %llu failed\n",
                !result.saved      ? "not saved"
                : !result.complete ? "stopped, run again to continue"
                : result.full      ? "complete, size limit reached"
                                   : "complete",
                (unsigned long long)result.done, (unsigned long long)result.total, (unsigned long long)result.compiled,
                (unsigned long long)result.too_large, (unsigned long long)result.failed);
    std::fflush(stdout);
    return !result.saved ? 1 : result.complete ? 0 : 130;
}
}

int gx2::prepare_shaders(uint64_t title, const std::vector<std::filesystem::path> &directories, unsigned workers) try {
    std::signal(SIGINT, [](int) { stop = true; });
    std::signal(SIGTERM, [](int) { stop = true; });
    if (vk::latte_cache_directory().empty()) throw std::runtime_error("the disk cache is off (RECOMP_LATTE_CACHE_DIR)");
    vk::Diagnostics diagnostics;
    vk::Device device({}, diagnostics);
    // Without it draws build whole pipelines, which depend on state that is not in the files.
    if (!device.fast_pipeline_link)
        throw std::runtime_error("the graphics driver does not support fast pipeline linking");
    const auto files = read_shader_files(directories, workers, stop, report("read"));
    std::printf(
        "files %llu, unreadable %llu, damaged %llu, without shaders %llu; vertex shaders %zu, pixel shaders %zu, pairs %zu, over the limits %llu\n",
        (unsigned long long)files.files, (unsigned long long)files.unreadable, (unsigned long long)files.damaged,
        (unsigned long long)files.without_shaders, files.vertex.size(), files.pixel.size(), files.pairs.size(),
        (unsigned long long)files.dropped);
    if (stop) return 130;
    // Without shaders there is nothing to save, and the title runs as before.
    if (files.vertex.empty()) return 0;
    return finish(vk::prepare_shaders(device, title, files, workers, stop, report("compile"),
                                      [](const vk::PrepareResult &result) { std::_Exit(finish(result)); }));
} catch (const std::exception &e) {
    std::fprintf(stderr, "Shaders were not prepared: %s\n", e.what());
    return 1;
}
