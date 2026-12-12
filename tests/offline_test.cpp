// The start of the processes behind the offline services (ios_offline.cpp): NIM's settings come back
// after a system format deleted nn.xml, and what a file holds is kept.
#include "../runtime/ios_offline.cpp"
#include <cassert>
#include <cstdarg>
#include <filesystem>
#include <optional>

namespace fs = std::filesystem;

__thread uint8_t *ppc_mem;
void ppc_no_process(const char *) { abort(); }
void ios::register_device(const char *, std::unique_ptr<Device>) {}
void log_line(const char *, ...) {}
bool net::connected() { return false; }

namespace {
std::optional<UcDb> g_db;
}
UcDb &ucdb() { return *g_db; }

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

    // A bundle with NIM leaves the settings to it.
    spit(nn, kAfterFormat);
    g_db.emplace(slc.string());
    ios::start_offline_processes(kNimBit);
    assert(slurp(nn) == kAfterFormat);

    // The host's NIM creates them with NIM's defaults and keeps the file's other items.
    ios::start_offline_processes(0);
    assert(ucdb().read(kPush, 1) == std::vector<uint8_t>{0});
    assert(ucdb().read(kUpdate, 1) == std::vector<uint8_t>{1});
    std::string text = slurp(nn);
    assert(text.find("<bgdl_testmode_enabled") != std::string::npos);
    assert(text.find("<push_delivery_enabled type=\"unsignedByte\" length=\"1\">0</push_delivery_enabled>") != std::string::npos);

    // A value the file holds stays.
    const uint8_t on = 1;
    bool written = ucdb().write(kPush, UcType::UnsignedByte, 1, &on);
    assert(written);
    ios::start_offline_processes(0);
    assert(ucdb().read(kPush, 1) == std::vector<uint8_t>{1});

    // Without the file, as right after a format, a new one holds them.
    fs::remove(nn);
    g_db.emplace(slc.string());
    ios::start_offline_processes(0);
    assert(ucdb().contains(kPush) && ucdb().contains(kUpdate));
    assert(ucdb().read(kPush, 1) == std::vector<uint8_t>{0});
    assert(fs::exists(nn));

    fs::remove_all(slc);
    puts("offline_test: all checks passed");
    return 0;
}
