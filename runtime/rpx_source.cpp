#include "rpx_source.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <openssl/evp.h>
#include <sys/stat.h>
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
    bool ok = EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) == 1 && EVP_DigestUpdate(ctx, data, size) == 1 &&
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

// The module's file in dir, ignoring case. Only an RPX or RPL counts: the launcher script beside a
// bundle has the module's bare name.
std::string find_in_dir(const fs::path &dir, const std::string &stem) {
    std::error_code ec;
    for (const char *ext : {".rpx", ".rpl"}) {
        fs::path candidate = dir / (stem + ext);
        if (fs::is_regular_file(candidate, ec)) return candidate.string();
    }
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code type;
        const std::string ext = it->path().extension().string();
        if ((iequals(ext, ".rpx") || iequals(ext, ".rpl")) && iequals(it->path().stem().string(), stem.c_str()) &&
            it->is_regular_file(type))
            return it->path().string();
    }
    return {};
}

std::vector<fs::path> module_directories(const std::string &bundle_path, const std::string &nand, uint64_t title_id) {
    std::vector<fs::path> dirs;
    if (!nand.empty()) {
        const fs::path root(nand);
        char high[9], low[9];
        snprintf(high, sizeof high, "%08x", (unsigned)(title_id >> 32));
        snprintf(low, sizeof low, "%08x", (unsigned)title_id);
        if (title_id) {
            // An installed update replaces files of the game's.
            if (!strcmp(high, "00050000")) dirs.push_back(root / "mlc/usr/title/0005000e" / low / "code");
            for (const char *titles : {"mlc/usr/title", "mlc/sys/title"})
                dirs.push_back(root / titles / high / low / "code");
        }
        for (const char *titles : {"slc/title", "mlc/sys/title"})
            dirs.push_back(root / titles / "00050010/1000400a/code");
    }
    const fs::path dir = fs::path(bundle_path).parent_path();
    for (const fs::path &base : {dir, dir / ".."})
        for (const char *code : {"vol/code", "code"}) dirs.push_back(base / code);
    dirs.push_back(dir);
    return dirs;
}

// Reads the first of the files whose SHA-256 matches. Otherwise error says what was wrong with them.
bool read_verified(const std::vector<std::string> &files, const char *sha256, std::string &path,
                   std::vector<uint8_t> &bytes, std::string &error) {
    std::string rejected;
    std::set<std::string> seen;
    for (const std::string &file : files) {
        if (!seen.insert(file).second) continue;
        std::string reason;
        if (read_file_bytes(file, bytes, reason)) {
            const std::string actual = sha256_bytes_hex(bytes.data(), bytes.size(), reason);
            if (iequals(actual, sha256)) return path = file, true;
            if (!actual.empty()) reason = file + " is a different version";
        }
        rejected += "; " + reason;
    }
    bytes.clear();
    error = "no original file with SHA-256 " + std::string(sha256) + rejected;
    return false;
}

// Whether the recompiler recorded this path beside the bundle, and the file is older than that record. The
// record can belong to a newer build that was stopped before its bundle was in place, so its hash has to be
// one of the bundle's.
bool recorded_before(const std::string &bundle_path, const std::set<std::string> &hashes, const fs::path &file) {
    const fs::path record = fs::path(bundle_path).replace_extension(".sources");
    struct stat recorded, now;
    if (stat(record.string().c_str(), &recorded) != 0 || stat(file.string().c_str(), &now) != 0 ||
        std::max(now.st_mtime, now.st_ctime) >= recorded.st_mtime)
        return false;
    std::error_code error;
    const std::string path = fs::canonical(file, error).string();
    std::ifstream in(record, std::ios::binary);
    for (std::string line; std::getline(in, line);)
        if (line.size() > 66 && line.compare(66, std::string::npos, path) == 0 && hashes.contains(line.substr(0, 64)))
            return true;
    return false;
}

std::string lowercase(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    return text;
}

// The file that Title::open (src/title.rs) takes as the program: the only .rpx, or the one cos.xml names.
// Null when neither tells. The files are by lowercase name.
const fs::path *program_of(const std::map<std::string, fs::path> &files) {
    const fs::path *only = nullptr;
    int programs = 0;
    for (const auto &[name, file] : files)
        if (name.ends_with(".rpx")) only = &file, programs++;
    if (programs == 1) return only;
    const auto cos = files.find("cos.xml");
    std::vector<uint8_t> bytes;
    std::string error;
    if (cos == files.end() || !read_file_bytes(cos->second.string(), bytes, error)) return nullptr;
    const std::string xml(bytes.begin(), bytes.end());
    size_t from = xml.find("<argstr");
    if (from != std::string::npos) from = xml.find('>', from);
    const size_t to = from == std::string::npos ? from : xml.find('<', from);
    if (to == std::string::npos) return nullptr;
    std::string name = xml.substr(from + 1, to - from - 1);
    name.erase(0, name.find_first_not_of(" \t\r\n"));
    name.erase(name.find_last_not_of(" \t\r\n") + 1);
    const auto named = files.find(lowercase(name));
    return named == files.end() ? nullptr : &named->second;
}

} // namespace

std::vector<std::string> recorded_files(const std::string &bundle_path, const char *sha256) {
    std::vector<std::string> files;
    std::ifstream in(fs::path(bundle_path).replace_extension(".sources"), std::ios::binary);
    for (std::string line; std::getline(in, line);)
        if (line.size() > 66 && line.compare(64, 2, "  ") == 0 && (!sha256 || iequals(line.substr(0, 64), sha256)))
            files.push_back(line.substr(66));
    return files;
}

bool installed_program_changed(const std::string &bundle_path, const std::set<std::string> &hashes,
                               const std::string &nand, uint64_t title_id) {
    if (nand.empty() || hashes.empty() || (title_id >> 32) != 0x00050000) return false;
    char low[9];
    snprintf(low, sizeof low, "%08x", (unsigned)title_id);
    std::map<std::string, fs::path> files;
    for (const char *group : {"0005000e", "00050000"}) {
        std::error_code error;
        for (const auto &entry :
             fs::directory_iterator(fs::path(nand) / "mlc/usr/title" / group / low / "code", error)) {
            files.emplace(lowercase(entry.path().filename().string()), entry.path());
        }
        // The game can be compiled from a dump and not be installed.
        if (error && !strcmp(group, "00050000")) return false;
    }
    const auto same = [&](const fs::path &file) {
        if (recorded_before(bundle_path, hashes, file)) return true;
        std::vector<uint8_t> bytes;
        std::string error;
        return read_file_bytes(file.string(), bytes, error) &&
               hashes.contains(sha256_bytes_hex(bytes.data(), bytes.size(), error));
    };
    const fs::path *const selected = program_of(files);
    if (selected && !same(*selected)) return true;
    bool programs = false, built = false;
    for (const auto &[name, file] : files) {
        if (name.ends_with(".rpl") && !same(file)) return true;
        if (selected || !name.ends_with(".rpx")) continue;
        programs = true;
        built = built || same(file);
    }
    return programs && !built;
}

bool load_module_source(const std::string &bundle_path, const char *module_name, const char *sha256,
                        const std::string &nand, uint64_t title_id, VerifiedRpx &out, std::string &error) {
    std::vector<std::string> files;
    const auto add = [&](const fs::path &dir) {
        std::string file = find_in_dir(dir, module_name);
        if (!file.empty()) files.push_back(std::move(file));
    };
    if (const char *dump = getenv("RECOMP_DUMP_DIR"); dump && *dump)
        for (const char *code : {"", "code", "vol/code"}) add(fs::path(dump) / code);
    if (const char *libraries = getenv("RECOMP_SYSTEM_LIBS"); libraries && *libraries) add(libraries);
    for (std::string &file : recorded_files(bundle_path, sha256)) files.push_back(std::move(file));
    for (const fs::path &dir : module_directories(bundle_path, nand, title_id)) add(dir);

    std::string path;
    std::vector<uint8_t> file;
    if (!read_verified(files, sha256, path, file, error)) {
        error = bundle_path + " needs the original " + module_name + ": " + error +
                ". Rebuild the title, or set RECOMP_DUMP_DIR to its directory";
        return false;
    }
    return parse_rpx(path, file, out, error);
}

bool load_firmware_source(const std::string &bundle_path, const char *sha256, std::vector<uint8_t> &out,
                          std::string &error) {
    std::vector<std::string> files;
    if (const char *file = getenv("RECOMP_FW_IMG"); file && *file) files.push_back(file);
    const auto add = [&](const fs::path &dir) {
        for (const char *name : {"fw-body.bin", "fw.img", "fw.bin"}) {
            std::error_code ec;
            if (fs::is_regular_file(dir / name, ec)) files.push_back((dir / name).string());
        }
    };
    if (const char *dump = getenv("RECOMP_DUMP_DIR"); dump && *dump) add(dump);
    for (std::string &file : recorded_files(bundle_path, sha256)) files.push_back(std::move(file));
    add(fs::path(bundle_path).parent_path());
    std::string path;
    if (read_verified(files, sha256, path, out, error)) return true;
    error = bundle_path + " needs the decrypted fw.img body: " + error +
            ". Choose it on Cafe's Storage page, or set RECOMP_FW_IMG to it";
    return false;
}

bool parse_rpx(const std::string &path, const std::vector<uint8_t> &file, VerifiedRpx &out, std::string &error) {
    if (file.size() < 0x34 ||
        memcmp(file.data(),
               "\x7f"
               "ELF\x01\x02",
               6) != 0 ||
        be16(file.data() + 0x12) != 20) {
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
