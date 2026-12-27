#include "bundle_status.h"
#include "check.h"
#include <elf.h>
#include <fstream>
#include <unistd.h>

int main() {
    char path[] = "bundle-test-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) return 1;
    close(fd);
    Elf64_Ehdr header{};
    memcpy(header.e_ident, ELFMAG, SELFMAG);
    header.e_ident[EI_CLASS] = ELFCLASS64;
    header.e_ident[EI_DATA] = ELFDATA2LSB;
    header.e_type = ET_DYN;
    auto write_bundle = [&](unsigned machine) {
        header.e_machine = machine;
        std::ofstream(path, std::ios::binary).write((const char *)&header, sizeof header);
        return bundle_status(path);
    };
#if defined(__aarch64__)
    constexpr unsigned native = EM_AARCH64, foreign = EM_X86_64;
#else
    constexpr unsigned native = EM_X86_64, foreign = EM_AARCH64;
#endif
    CHECK(write_bundle(native).empty());
    const auto error = write_bundle(foreign);
    CHECK(error.find("ARM64") != std::string::npos);
    CHECK(error.find("x86-64") != std::string::npos);
    CHECK(error.find("Rebuild") != std::string::npos);
    const std::string manifest = std::string(path) + ".build.json";
    std::ofstream(manifest) << "{\"abi_version\": " << RECOMP_ABI_VERSION << "}";
    CHECK(bundle_status(path) == error);
    std::ofstream(manifest) << "{\"abi_version\": 0}";
    CHECK(write_bundle(native).find("ABI 0") != std::string::npos);
    std::remove(manifest.c_str());
    std::remove(path);
    return g_failures != 0;
}
