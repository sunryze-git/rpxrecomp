#pragma once
#include <cstdint>
#include <string>
#include <vector>

struct VerifiedRpx {
    std::string path;
    std::vector<std::vector<uint8_t>> sections;
};

// Computes the lowercase hex SHA-256 digest of a file, or returns empty string with `error` set.
std::string sha256_file_hex(const std::string &path, std::string &error);

// Locates an original RPX/RPL file for `module_name` relative to `bundle_path` and env search dirs.
std::string find_module_file(const std::string &bundle_path, const char *module_name);

// Verifies `path`'s SHA-256 against `expected_sha256` and parses/inflates its ELF/RPL sections.
bool load_verified_rpx(const std::string &path, const char *expected_sha256, VerifiedRpx &out, std::string &error);
