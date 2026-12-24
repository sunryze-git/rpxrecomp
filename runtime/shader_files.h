// Finds the vertex and pixel shaders stored in a title's installed files, for compiling them before the title
// asks for them. The files are untrusted: a damaged or unknown one is counted and skipped.
#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace gx2 {
struct StoredShader {
    std::string code;
    // The register words of GX2VertexShader or GX2PixelShader that decide the translation.
    std::array<uint32_t, 52> regs{};
    auto operator<=>(const StoredShader &) const = default;
};
struct ShaderFiles {
    static constexpr size_t max_shaders = 65536, max_pairs = 131072, max_code = size_t(256) << 20;
    std::vector<StoredShader> vertex, pixel;
    // Indices of the shaders stored to be used together.
    std::vector<std::pair<uint32_t, uint32_t>> pairs;
    uint64_t files{}, unreadable{}, damaged{}, without_shaders{};
    // Shaders and pairs left out because of the limits above.
    uint64_t dropped{};
};
using ShaderProgress = std::function<void(uint64_t done, uint64_t total)>;
// Reads every regular file under the directories, without following links out of them. Directories that do not
// exist are skipped. File contents, packed and unpacked, take up to memory bytes together, and a file that needs
// more is unreadable. Below the limits the result does not depend on the number of workers.
ShaderFiles read_shader_files(const std::vector<std::filesystem::path> &directories, unsigned workers,
                              const std::atomic<bool> &cancel, const ShaderProgress &progress,
                              size_t memory = size_t(1) << 30);
}
