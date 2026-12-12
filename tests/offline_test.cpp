// Startup after a format, with and without the processes that own each setting.
#include "fs.h"
#include "ios.h"
#include "net.h"
#include "ucdb.h"
#include <cassert>
#include <cstdio>
#include <filesystem>
#include <optional>

namespace fs = std::filesystem;

namespace {
std::optional<UcDb> g_db;
std::unique_ptr<Nand> g_nand;
bool g_connected = false;
}
UcDb &ucdb() { return *g_db; }
Nand &nand() { return *g_nand; }
bool net::connected() { return g_connected; }
void net::save_host_profile() {}

static std::string slurp(const fs::path &path) {
    std::string text;
    if (FILE *file = fopen(path.c_str(), "rb")) {
        char buffer[4096];
        size_t count;
        while ((count = fread(buffer, 1, sizeof buffer, file)) > 0) text.append(buffer, count);
        fclose(file);
    }
    return text;
}

static void spit(const fs::path &path, const std::string &text) {
    fs::create_directories(path.parent_path());
    FILE *file = fopen(path.c_str(), "wb");
    fwrite(text.data(), 1, text.size(), file);
    fclose(file);
}

constexpr const char *kPush = "nn.nim.auto_title_delivery.push_delivery_enabled";
constexpr const char *kUpdate = "nn.nim.auto_title_delivery.update_list_enabled";
constexpr uint32_t kNimBit = 1u << 11;
constexpr uint32_t kFsBit = 1u << 5, kPadBit = 1u << 6, kNetBit = 1u << 7;

static void test_network_time(const fs::path &root) {
    fs::create_directories(root / "mlc");
    std::string error;
    g_nand = Nand::open(root.string(), error);
    assert(g_nand);
    fs::path dir = root / "mlc/usr/save/system/acp/networkTime";
    fs::path offset = dir / "offset.dat", flag = dir / "rtcflag0.dat";
    const std::string epoch("\x00\x03\x5d\x01\x3b\x37\xe0\x00", 8);
    const std::string clear(4, '\0'), invalid("\0\0\0\1", 4);

    ios::start_offline_processes(0);
    assert(!fs::exists(dir));
    g_connected = true;
    ios::start_offline_processes(kNimBit);
    assert(!fs::exists(dir));
    ios::start_offline_processes(0);
    assert(slurp(offset) == epoch && slurp(flag) == clear);

    // A console can have a different RTC base. A missing flag also means valid.
    const std::string imported("\0\x06\x40\x12\x34\x56\x78\x90", 8);
    spit(offset, imported);
    ios::start_offline_processes(0);
    assert(slurp(offset) == imported);
    fs::remove(flag);
    ios::start_offline_processes(0);
    assert(slurp(offset) == imported && !fs::exists(flag));

    spit(flag, invalid);
    spit(dir / "rtcflag1.dat", invalid);
    g_connected = false;
    ios::start_offline_processes(0);
    assert(slurp(offset) == imported && slurp(flag) == invalid);
    g_connected = true;
    ios::start_offline_processes(0);
    assert(slurp(offset) == epoch && slurp(flag) == clear);
    assert(slurp(dir / "rtcflag1.dat") == invalid);
    spit(offset, "short");
    ios::start_offline_processes(0);
    assert(slurp(offset) == epoch);
    g_nand.reset();
}

// nn.xml as the processes left it after a format, without NIM's items.
static const char *const kAfterFormat = "<?xml version=\"1.0\" encoding=\"utf-8\"?> \n"
                                        "<nn type=\"complex\"> \n"
                                        "  <boss type=\"complex\"> \n"
                                        "    <bgdl_testmode_enabled type=\"unsignedByte\" length=\"1\" access=\"777\">0</bgdl_testmode_enabled></boss>\n"
                                        "\n"
                                        "</nn>\n";

int main() {
    const char *temp = getenv("TMPDIR");
    std::string pattern = std::string(temp ? temp : "/tmp") + "/offline-test-XXXXXX";
    if (!mkdtemp(pattern.data())) return 2;
    fs::path slc = pattern, nn = slc / "proc/prefs/nn.xml";

    // A bundle with these processes leaves their settings to them.
    spit(nn, kAfterFormat);
    g_db.emplace(slc.string());
    ios::start_offline_processes(kNimBit | kFsBit | kPadBit | kNetBit);
    assert(slurp(nn) == kAfterFormat);
    assert(!fs::exists(nn.parent_path() / "ums.xml"));
    assert(!fs::exists(nn.parent_path() / "btStd.xml"));
    assert(!fs::exists(nn.parent_path() / "NETCmn.xml"));
    assert(!fs::exists(nn.parent_path() / "NETCfg0.xml"));

    // Each host service runs independently of the others.
    ios::start_offline_processes(kNimBit | kPadBit | kNetBit);
    assert(fs::exists(nn.parent_path() / "ums.xml") && slurp(nn) == kAfterFormat);
    assert(!fs::exists(nn.parent_path() / "btStd.xml"));
    ios::start_offline_processes(kNimBit | kNetBit);
    assert(fs::exists(nn.parent_path() / "btStd.xml") && !fs::exists(nn.parent_path() / "NETCmn.xml"));
    ios::start_offline_processes(kNimBit);
    assert(fs::exists(nn.parent_path() / "NETCmn.xml") && slurp(nn) == kAfterFormat);

    // The host's NIM keeps the file's other items.
    ios::start_offline_processes(0);
    assert(ucdb().read(kPush, 1) == std::vector<uint8_t>{0});
    assert(ucdb().read(kUpdate, 1) == std::vector<uint8_t>{1});
    std::string text = slurp(nn);
    assert(text.find("<bgdl_testmode_enabled") != std::string::npos);
    assert(text.find("<push_delivery_enabled type=\"unsignedByte\" length=\"1\">0</push_delivery_enabled>") != std::string::npos);

    UcDb disk(slc.string());
    assert(disk.contains("ums.keep_alive") && disk.read("ums.keep_alive", 1)[0] == 0);
    assert(disk.contains("btStd.devInfo") && disk.read("btStd.devInfo", 1121) == std::vector<uint8_t>(1121));
    assert(disk.contains("btStd.devInfoExt") && disk.read("btStd.devInfoExt", 18) == std::vector<uint8_t>(18));
    assert(disk.read("btStd.fwVer", 2) == (std::vector<uint8_t>{2, 5}));
    assert(disk.read("NETCmn.version", 4) == (std::vector<uint8_t>{0x3e, 0x19, 0x99, 0x9a}));
    assert(disk.contains("NETCmn.default_netconf") && disk.contains("NETCmn.compat_default_id"));
    for (unsigned i = 0; i < 6; ++i) {
        std::string n = std::to_string(i), prefix = "NETCfg" + n + ".";
        assert(disk.contains("NETCmn.profile_state.state" + n) && !disk.get_u32("NETCmn.profile_state.state" + n));
        assert(disk.contains("NETCmn.valid_flag.flag" + n) && !disk.get_u32("NETCmn.valid_flag.flag" + n));
        assert(disk.get_u32(prefix + "wl0.if_mtu") == 1400 && disk.get_u32(prefix + "eth0.if_mtu") == 1400);
        assert(disk.read(prefix + "eth_cfg.negotiation", 2) == (std::vector<uint8_t>{0, 2}));
        assert(disk.read(prefix + "proxy.port", 2) == (std::vector<uint8_t>{0, 80}));
        assert(disk.contains(prefix + "wifi.config.manual.ssid") && disk.contains(prefix + "aoss.config3.privacy.s.aes.key"));
    }
    assert(!fs::exists(nn.parent_path() / "NETCfg6.xml"));

    // A value the file holds stays.
    const uint8_t on = 1;
    bool written = ucdb().write(kPush, UcType::UnsignedByte, 1, &on);
    assert(written);
    disk.set_u32("NETCfg3.wl0.if_mtu", 1420);
    disk.set_u32("NETCmn.default_netconf", 3);
    assert(disk.write("ums.keep_alive", UcType::UnsignedByte, 1, &on));
    assert(disk.remove("NETCfg5"));
    ucdb().apply_overrides("NETCfg5.wl0.if_mtu=0,0,5,220");
    ios::start_offline_processes(0);
    assert(ucdb().read(kPush, 1) == std::vector<uint8_t>{1});
    assert(disk.get_u32("NETCfg3.wl0.if_mtu") == 1420 && disk.get_u32("NETCmn.default_netconf") == 3);
    assert(disk.read("ums.keep_alive", 1)[0] == 1);
    assert(disk.get_u32("NETCfg5.wl0.if_mtu") == 1400 && ucdb().get_u32("NETCfg5.wl0.if_mtu") == 1500);

    // A partially written file is left for its owner to finish.
    fs::path bt = nn.parent_path() / "btStd.xml";
    spit(bt, "<btStd");
    ios::start_offline_processes(0);
    assert(slurp(bt) == "<btStd");

    // Without the file, as right after a format, a new one holds them.
    fs::remove(nn);
    g_db.emplace(slc.string());
    ios::start_offline_processes(0);
    assert(ucdb().contains(kPush) && ucdb().contains(kUpdate));
    assert(ucdb().read(kPush, 1) == std::vector<uint8_t>{0});
    assert(fs::exists(nn));

    test_network_time(slc / "nand");
    fs::remove_all(slc);
    puts("offline_test: all checks passed");
    return 0;
}
