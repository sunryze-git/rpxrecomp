// Startup state for processes absent from the IOSU bundle.
#include "clock.h"
#include "fs.h"
#include "ios.h"
#include "net.h"
#include "ucdb.h"
#include <cerrno>

namespace {

constexpr uint32_t kFsPid = 5, kPadPid = 6, kNetPid = 7, kNimPid = 11;
constexpr unsigned kProfiles = 6;

UcDb::Setting word(const std::string &key, uint32_t value = 0) {
    return {key, UcType::UnsignedInt, {uint8_t(value >> 24), uint8_t(value >> 16), uint8_t(value >> 8), uint8_t(value)}};
}

UcDb::Setting half(const std::string &key, uint16_t value = 0) {
    return {key, UcType::UnsignedShort, {uint8_t(value >> 8), uint8_t(value)}};
}

// NET builds six empty profiles (0x1230c9d0, defaults at 0x12312a08) and writes their
// common state last (0x12311290). The spelling of if_sate is part of the UC key.
void start_net(UcDb &db) {
    std::vector<UcDb::Setting> profile;
    auto interface = [&](const std::string &prefix) {
        profile.push_back(half(prefix + "if_index"));
        profile.push_back(half(prefix + "if_sate"));
        profile.push_back(word(prefix + "if_mtu", 1400));
        for (const char *field : {"mode", "addr", "netmask", "nexthop", "ns1", "ns2"})
            profile.push_back(word(prefix + "ipv4_info." + field));
    };
    auto wifi = [&](const std::string &prefix) {
        profile.push_back({prefix + "ssid", UcType::HexBinary, std::vector<uint8_t>(32)});
        profile.push_back(half(prefix + "ssidlength"));
        profile.push_back(half(prefix + "privacy.mode"));
        profile.push_back(half(prefix + "privacy.s.aes.key_len"));
        profile.push_back({prefix + "privacy.s.aes.key", UcType::HexBinary, std::vector<uint8_t>(64)});
    };
    interface("wl0.");
    profile.push_back(half("wifi.config_method"));
    wifi("wifi.config.manual.");
    interface("eth0.");
    profile.push_back(half("eth_cfg.speed"));
    profile.push_back(half("eth_cfg.duplex"));
    profile.push_back(half("eth_cfg.negotiation", 2));
    profile.push_back(half("proxy.use_proxy"));
    profile.push_back(half("proxy.port", 80));
    profile.push_back(word("proxy.auth_type"));
    profile.push_back({"proxy.host", UcType::String, std::vector<uint8_t>(128)});
    profile.push_back({"proxy.username", UcType::String, std::vector<uint8_t>(128)});
    profile.push_back({"proxy.password", UcType::String, std::vector<uint8_t>(64)});
    profile.push_back({"proxy.noproxy_hosts", UcType::String, std::vector<uint8_t>(128)});
    for (unsigned i = 0; i < 4; ++i) wifi("aoss.config" + std::to_string(i) + ".");

    std::vector<UcDb::Setting> common = {
        {"version", UcType::Float, {0x3e, 0x19, 0x99, 0x9a}}, // 0.15
        word("default_netconf"),
    };
    for (unsigned i = 0; i < kProfiles; ++i) {
        db.seed("NETCfg" + std::to_string(i), profile);
        common.push_back(word("profile_state.state" + std::to_string(i)));
        common.push_back(word("valid_flag.flag" + std::to_string(i)));
    }
    common.push_back(word("compat_default_id"));
    db.seed("NETCmn", common);
}

bool write_time_file(const std::string &path, const auto &value) {
    FILE *file = nand().open_file(path, "wb");
    if (!file) return false;
    bool written = fwrite(&value, sizeof value, 1, file) == 1;
    return fclose(file) == 0 && written;
}

// ACP loads the offset before the first title starts (0xe0016b1c). A missing RTC flag
// means zero, but a nonzero flag invalidates the saved offset (0xe0016224).
void sync_network_time() {
    if (!net::connected() || nand().slc_directory().empty()) return;
    const std::string dir = "/vol/storage_mlc01/usr/save/system/acp/networkTime/";
    NandPath offset = nand().resolve({}, dir + "offset.dat", NandIntent::Write);
    NandPath flag = nand().resolve({}, dir + "rtcflag0.dat", NandIntent::Write);
    if (offset.status != NandStatus::Ok || flag.status != NandStatus::Ok) return;

    uint32_t invalid = 0;
    if (FILE *file = nand().open_file(flag.host, "rb")) {
        if (fread(&invalid, sizeof invalid, 1, file) != 1) invalid = 1;
        bool error = ferror(file);
        fclose(file);
        if (error) return;
    } else if (errno != ENOENT) {
        return;
    }
    uint64_t saved;
    if (FILE *file = nand().open_file(offset.host, "rb")) {
        bool complete = fread(&saved, sizeof saved, 1, file) == 1;
        bool error = ferror(file);
        fclose(file);
        if (error || (complete && !invalid)) return;
    } else if (errno != ENOENT) {
        return;
    }

    // ACP saves Unix time minus RTC_COUNTER in microseconds (0xe0016160, 0xe00168bc).
    // Both clocks follow the same time source, so only their epochs differ.
    if (!nand().make_dirs(offset.host.substr(0, offset.host.rfind('/')))) return;
    uint64_t value = __builtin_bswap64(guest_clock::kEpochOffset * 1000000);
    if (!write_time_file(offset.host, value) || !write_time_file(flag.host, uint32_t{0}))
        fprintf(stderr, "ACP: cannot save network time in %s\n", offset.host.c_str());
}

} // namespace

void ios::start_offline_processes(uint32_t recompiled) {
    UcDb &db = ucdb();
    // FS defaults USB storage keep-alive to off on a missing key (0x1077f574).
    if (!(recompiled & (1u << kFsPid))) db.seed("ums", {{"keep_alive", UcType::UnsignedByte, {0}}});
    // PAD writes the paired remotes and Bluetooth firmware version (0x11f41a2c, 0x11f417cc).
    // No remotes are paired. Use the version reported by the dumped console's controller.
    if (!(recompiled & (1u << kPadPid)))
        db.seed("btStd", {{"devInfo", UcType::HexBinary, std::vector<uint8_t>(0x461)},
                          {"fwVer", UcType::HexBinary, {2, 5}},
                          {"devInfoExt", UcType::HexBinary, std::vector<uint8_t>(18)}}, "777");
    if (!(recompiled & (1u << kNetPid))) {
        start_net(db);
        net::save_host_profile();
    }
    // NIM 0xe2022cf0 via 0xe2022b64. The Menu asserts if push_delivery_enabled is missing.
    if (!(recompiled & (1u << kNimPid))) {
        db.seed("nn", {{"nim.auto_title_delivery.push_delivery_enabled", UcType::UnsignedByte, {0}},
                       {"nim.auto_title_delivery.update_list_enabled", UcType::UnsignedByte, {1}}});
        sync_network_time();
    }
}
