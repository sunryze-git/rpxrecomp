#include "rpx_source.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <openssl/evp.h>
#include <zlib.h>

namespace fs = std::filesystem;

namespace {

constexpr uint32_t kShtNobits = 8;
constexpr uint32_t kShfRplZlib = 0x08000000u;

uint16_t be16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }

uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

std::string sha256_bytes_hex(const uint8_t *data, size_t size, std::string &error) {
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (!ctx) {
        error = "EVP_MD_CTX_new failed";
        return {};
    }
    uint8_t digest[EVP_MAX_MD_SIZE];
    unsigned int digest_len = 0;
    bool ok = EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) == 1 &&
              EVP_DigestUpdate(ctx, data, size) == 1 &&
              EVP_DigestFinal_ex(ctx, digest, &digest_len) == 1;
    EVP_MD_CTX_free(ctx);
    if (!ok) {
        error = "OpenSSL SHA-256 digest failed";
        return {};
    }
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(digest_len * 2);
    for (unsigned int i = 0; i < digest_len; i++) {
        out.push_back(kHex[digest[i] >> 4]);
        out.push_back(kHex[digest[i] & 0x0f]);
    }
    return out;
}

bool read_file_bytes(const std::string &path, std::vector<uint8_t> &out, std::string &error) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) {
        error = "cannot open " + path;
        return false;
    }
    std::streamsize size = in.tellg();
    if (size < 0) {
        error = "cannot stat " + path;
        return false;
    }
    out.resize((size_t)size);
    in.seekg(0, std::ios::beg);
    if (size > 0 && !in.read(reinterpret_cast<char *>(out.data()), size)) {
        error = "cannot read " + path;
        return false;
    }
    return true;
}

bool iequals(const std::string &a, const char *b) {
    if (!b || a.size() != strlen(b)) return false;
    for (size_t i = 0; i < a.size(); i++) {
        if (std::tolower((unsigned char)a[i]) != std::tolower((unsigned char)b[i])) return false;
    }
    return true;
}

std::string find_in_dir(const fs::path &dir, const std::string &stem) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return {};
    const char *exts[] = {"", ".rpx", ".rpl"};
    for (const char *ext : exts) {
        fs::path candidate = dir / (stem + ext);
        if (fs::is_regular_file(candidate, ec)) return candidate.string();
    }
    for (const auto &entry : fs::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        std::string fname = entry.path().filename().string();
        std::string fstem = entry.path().stem().string();
        if (iequals(fname, stem.c_str()) || iequals(fstem, stem.c_str())) return entry.path().string();
    }
    return {};
}

} // namespace

std::string sha256_file_hex(const std::string &path, std::string &error) {
    std::vector<uint8_t> bytes;
    if (!read_file_bytes(path, bytes, error)) return {};
    return sha256_bytes_hex(bytes.data(), bytes.size(), error);
}

std::string find_module_file(const std::string &bundle_path, const char *module_name) {
    if (!module_name || !*module_name) return {};
    std::vector<fs::path> dirs;
    if (const char *dump_dir = getenv("RECOMP_DUMP_DIR"); dump_dir && *dump_dir) {
        fs::path d(dump_dir);
        dirs.push_back(d);
        dirs.push_back(d / "code");
        dirs.push_back(d / "vol" / "code");
    }
    fs::path bdir = fs::path(bundle_path).parent_path();
    if (!bdir.empty()) {
        dirs.push_back(bdir / "vol" / "code");
        dirs.push_back(bdir / "code");
        dirs.push_back(bdir);
        if (bdir.has_parent_path()) {
            dirs.push_back(bdir.parent_path() / "vol" / "code");
            dirs.push_back(bdir.parent_path() / "code");
        }
    }
    if (const char *sys_libs = getenv("RECOMP_SYSTEM_LIBS"); sys_libs && *sys_libs) {
        dirs.push_back(fs::path(sys_libs));
    }
    for (const fs::path &dir : dirs) {
        std::string found = find_in_dir(dir, module_name);
        if (!found.empty()) return found;
    }
    return {};
}

bool load_verified_rpx(const std::string &path, const char *expected_sha256, VerifiedRpx &out, std::string &error) {
    std::vector<uint8_t> file;
    if (!read_file_bytes(path, file, error)) return false;

    if (expected_sha256 && *expected_sha256) {
        std::string actual = sha256_bytes_hex(file.data(), file.size(), error);
        if (actual.empty()) return false;
        if (!iequals(actual, expected_sha256)) {
            error = "SHA-256 mismatch for " + path + ": expected " + expected_sha256 + ", got " + actual;
            return false;
        }
    }

    if (file.size() < 0x34 || memcmp(file.data(), "\x7f" "ELF\x01\x02", 6) != 0 || be16(file.data() + 0x12) != 20) {
        error = path + " is not a valid PowerPC RPX/RPL ELF";
        return false;
    }

    size_t shoff = be32(file.data() + 0x20);
    size_t shentsize = be16(file.data() + 0x2E);
    size_t shnum = be16(file.data() + 0x30);
    if (shentsize < 40 || shoff + shnum * shentsize > file.size()) {
        error = path + ": section headers out of range";
        return false;
    }

    out.path = path;
    out.sections.clear();
    out.sections.resize(shnum);

    for (size_t i = 0; i < shnum; i++) {
        const uint8_t *h = file.data() + shoff + i * shentsize;
        uint32_t kind = be32(h + 4);
        uint32_t flags = be32(h + 8);
        size_t offset = be32(h + 16);
        size_t size = be32(h + 20);
        if (kind == kShtNobits || offset == 0 || size == 0) continue;
        if (offset + size > file.size()) {
            error = path + ": section " + std::to_string(i) + " out of range";
            return false;
        }
        const uint8_t *raw = file.data() + offset;
        if (flags & kShfRplZlib) {
            if (size < 4) {
                error = path + ": compressed section " + std::to_string(i) + " too short";
                return false;
            }
            uLongf mem_size = be32(raw);
            out.sections[i].resize(mem_size);
            int rc = uncompress(out.sections[i].data(), &mem_size, raw + 4, (uLong)(size - 4));
            if (rc != Z_OK || mem_size != out.sections[i].size()) {
                error = path + ": inflate failed for section " + std::to_string(i);
                return false;
            }
        } else {
            out.sections[i].assign(raw, raw + size);
        }
    }
    return true;
}
