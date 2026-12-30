// The lookup of a bundle's original files (runtime/rpx_source.cpp), with synthetic RPX files.
#include "rpx_source.h"
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <openssl/evp.h>
#include <zlib.h>

namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;

static void put32(Bytes &out, size_t at, uint32_t value) {
    for (int i = 0; i < 4; i++) out[at + i] = (uint8_t)(value >> (24 - 8 * i));
}

// A null section, a plain one and a deflated one, both holding text.
static Bytes make_rpx(const std::string &text) {
    uLongf packed_size = compressBound(text.size());
    Bytes packed(packed_size);
    assert(compress(packed.data(), &packed_size, (const Bytef *)text.data(), text.size()) == Z_OK);
    const size_t plain = 0x34 + 3 * 40, deflated = plain + text.size();
    Bytes file(deflated + 4 + packed_size);
    memcpy(file.data(),
           "\x7f"
           "ELF\x01\x02",
           6);
    file[0x13] = 20; // PowerPC
    put32(file, 0x20, 0x34);
    file[0x2F] = 40;
    file[0x31] = 3;
    const auto section = [&](int n, uint32_t flags, size_t offset, size_t size) {
        put32(file, 0x34 + n * 40 + 4, 1);
        put32(file, 0x34 + n * 40 + 8, flags);
        put32(file, 0x34 + n * 40 + 16, (uint32_t)offset);
        put32(file, 0x34 + n * 40 + 20, (uint32_t)size);
    };
    section(1, 0, plain, text.size());
    section(2, 0x08000000, deflated, 4 + packed_size);
    memcpy(&file[plain], text.data(), text.size());
    put32(file, deflated, (uint32_t)text.size());
    memcpy(&file[deflated + 4], packed.data(), packed_size);
    return file;
}

static void write(const fs::path &path, const Bytes &bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write((const char *)bytes.data(), (std::streamsize)bytes.size());
    assert(out.good());
}

static std::string sha256(const Bytes &bytes) {
    uint8_t digest[EVP_MAX_MD_SIZE];
    unsigned size = 0;
    assert(EVP_Digest(bytes.data(), bytes.size(), digest, &size, EVP_sha256(), nullptr) == 1);
    std::string text;
    for (unsigned i = 0; i < size; i++) {
        char hex[3];
        snprintf(hex, sizeof hex, "%02x", digest[i]);
        text += hex;
    }
    return text;
}

int main() {
    for (const char *name : {"RECOMP_DUMP_DIR", "RECOMP_SYSTEM_LIBS", "RECOMP_FW_IMG"}) unsetenv(name);
    char pattern[] = "/tmp/rpx-source-XXXXXX";
    assert(mkdtemp(pattern));
    const fs::path root = pattern, nand = root / "nand", bundle = root / "bundles/set/set.so";
    const Bytes good = make_rpx("the module's data"), old = make_rpx("another version");
    const std::string hash = sha256(good);
    const uint64_t system_title = 0x0005001010047100, game = 0x0005000010101010;

    VerifiedRpx out;
    std::string error;
    const auto load = [&](uint64_t title, const char *name = "set") {
        out = {};
        error.clear();
        return load_module_source(bundle.string(), name, hash.c_str(), nand.string(), title, out, error);
    };
    const auto loaded = [&](const fs::path &from) {
        const std::string text = "the module's data";
        return out.path == from.string() && out.sections.size() == 3 && out.sections[0].empty() &&
               out.sections[1] == Bytes(text.begin(), text.end()) && out.sections[2] == out.sections[1];
    };

    // The bundle's launcher script has the module's name and is not a candidate.
    write(root / "bundles/set/set", {'#', '!'});
    assert(!load(system_title));
    assert(error.find("different version") == std::string::npos && error.find(hash) != std::string::npos);

    // A --nand bundle finds a system title, a game and the OS title's libraries in the NAND.
    const fs::path system_file = nand / "mlc/sys/title/00050010/10047100/code/Set.RPX";
    write(system_file, good);
    assert(load(system_title) && loaded(system_file));
    const fs::path game_file = nand / "mlc/usr/title/00050000/10101010/code/set.rpx";
    write(game_file, good);
    assert(load(game) && loaded(game_file));
    const fs::path library = nand / "slc/title/00050010/1000400a/code/coreinit.rpl";
    write(library, good);
    assert(load(0, "coreinit") && loaded(library));

    // The game's update comes first when the program was built from it, and is passed over when not.
    const fs::path update_file = nand / "mlc/usr/title/0005000e/10101010/code/set.rpx";
    write(update_file, old);
    assert(load(game) && loaded(game_file));
    write(update_file, good);
    assert(load(game) && loaded(update_file));

    // A bundle built from other files than the installed ones is outdated. The update's come first, and its
    // other libraries count.
    const std::set<std::string> built{sha256(good)};
    const auto changed = [&] { return installed_program_changed(bundle.string(), built, nand.string(), game); };
    assert(!changed());
    write(update_file, old);
    assert(changed());
    assert(!installed_program_changed(bundle.string(), {sha256(old)}, nand.string(), game));
    const fs::path extra = update_file.parent_path() / "extra.rpl", spare = update_file.parent_path() / "spare.rpx";
    write(update_file, good);
    write(extra, old);
    assert(changed());
    fs::remove(extra);
    // Of several programs, one is built.
    write(spare, old);
    assert(!changed());
    fs::remove(spare);
    // A file that the record names and that is older needs no reading.
    const std::string update_line = sha256(good) + "  " + fs::canonical(update_file).string() + "\n";
    const fs::path sources = root / "bundles/set/set.sources";
    write(sources, Bytes(update_line.begin(), update_line.end()));
    write(update_file, old);
    assert(changed());
    fs::last_write_time(sources, fs::last_write_time(update_file) + std::chrono::seconds(5));
    assert(!changed());
    // A build that was stopped leaves its record beside the older bundle. The record is right about the file.
    const std::string next_line = sha256(old) + "  " + fs::canonical(update_file).string() + "\n";
    write(sources, Bytes(next_line.begin(), next_line.end()));
    fs::last_write_time(sources, fs::last_write_time(update_file) + std::chrono::seconds(5));
    assert(changed());
    fs::remove(sources);
    write(update_file, good);
    // With several programs, cos.xml names the one to build, the update's before the game's.
    const auto select = [&](const fs::path &code, const std::string &name) {
        const std::string xml = "<app><argstr type=\"string\"> " + name + " </argstr></app>";
        write(code / "cos.xml", Bytes(xml.begin(), xml.end()));
    };
    const fs::path game_code = game_file.parent_path(), update_code = update_file.parent_path();
    fs::remove(update_file);
    assert(!changed());
    write(update_code / "next.rpx", old);
    select(game_code, "set.rpx");
    assert(!changed());
    select(update_code, "NEXT.rpx");
    assert(changed());
    write(update_code / "next.rpx", good);
    write(game_file, old);
    assert(!changed());
    fs::remove(game_code / "cos.xml");
    fs::remove(update_code / "cos.xml");
    fs::remove(update_code / "next.rpx");
    write(game_file, good);
    write(update_file, good);
    // Neither a system title nor a game that is not installed can be told.
    assert(!installed_program_changed(bundle.string(), {"x"}, nand.string(), system_title));
    assert(!installed_program_changed(bundle.string(), {"x"}, nand.string(), game + 1));

    // The recorded path needs no NAND. Once that file changes, the NAND's copy still serves.
    const fs::path recorded = root / "my dump/program.elf";
    write(recorded, good);
    const std::string line = sha256(old) + "  /nowhere\n" + hash + "  " + recorded.string() + "\n";
    write(root / "bundles/set/set.sources", Bytes(line.begin(), line.end()));
    assert(load(system_title) && loaded(recorded));
    write(recorded, old);
    assert(load(system_title) && loaded(system_file));
    write(system_file, old);
    assert(!load(system_title));
    assert(error.find(recorded.string() + " is a different version") != std::string::npos);
    assert(error.find(system_file.string() + " is a different version") != std::string::npos);

    // RECOMP_DUMP_DIR names a title directory. A stale file in it does not hide a good one.
    const fs::path dump_file = root / "dump/code/set.rpx";
    write(dump_file, good);
    setenv("RECOMP_DUMP_DIR", (root / "dump").c_str(), 1);
    assert(load(system_title) && loaded(dump_file));
    write(dump_file, old);
    write(system_file, good);
    assert(load(system_title) && loaded(system_file));
    unsetenv("RECOMP_DUMP_DIR");

    // Nor does a stale file beside the bundle hide one in its parent directory.
    const fs::path near = root / "bundles/set/code/lone.rpx", parent = root / "bundles/code/lone.rpx";
    write(near, old);
    write(parent, good);
    assert(load(system_title, "lone") && fs::equivalent(out.path, parent));

    // The firmware body: the recorded path, then the one beside the bundle.
    const fs::path iosu = root / "iosu/iosu.so", body = root / "fw/body.bin", beside = root / "iosu/fw-body.bin";
    Bytes fw;
    assert(!load_firmware_source(iosu.string(), hash.c_str(), fw, error) && fw.empty());
    write(body, good);
    const std::string fw_line = hash + "  " + body.string() + "\n";
    write(root / "iosu/iosu.sources", Bytes(fw_line.begin(), fw_line.end()));
    assert(load_firmware_source(iosu.string(), hash.c_str(), fw, error) && fw == good);
    write(body, old);
    assert(!load_firmware_source(iosu.string(), hash.c_str(), fw, error) && fw.empty());
    write(beside, good);
    assert(load_firmware_source(iosu.string(), hash.c_str(), fw, error) && fw == good);

    // Damaged files are refused, whatever their hash.
    assert(!parse_rpx("x", {}, out, error));
    for (size_t size : {size_t(0x20), size_t(0x40), good.size() - 1}) {
        Bytes cut(good.begin(), good.begin() + (std::ptrdiff_t)size);
        assert(!parse_rpx("x", cut, out, error));
    }
    // The section table's offset, then a section's offset and size, at the ends of their range.
    for (size_t field : {size_t(0x20), size_t(0x34 + 40 + 16), size_t(0x34 + 40 + 20)}) {
        for (uint32_t value : {0xFFFFFFFFu, 0xFFFFFF00u, 0x80000000u}) {
            Bytes bad = good;
            put32(bad, field, value);
            assert(!parse_rpx("x", bad, out, error));
        }
    }
    Bytes both = good;
    put32(both, 0x34 + 40 + 16, 0xFFFFFFFF);
    put32(both, 0x34 + 40 + 20, 0xFFFFFFFF);
    assert(!parse_rpx("x", both, out, error));
    fs::remove_all(root);
    puts("rpx_source_test: ok");
}
