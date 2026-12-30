#include "mods.h"
#include "clock.h"
#include "platform.h"
#define RECOMP_MOD_HOST
#include "recomp_mod_abi.h"
#include <algorithm>
#include <bit>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <optional>
#include <sstream>
#include <utility>

namespace fs = std::filesystem;
namespace mods {
namespace {
std::string trim(std::string s) {
    auto ws = [](unsigned char c) { return std::isspace(c); };
    while (!s.empty() && ws(s.front())) s.erase(s.begin());
    while (!s.empty() && ws(s.back())) s.pop_back();
    return s;
}
std::string unquote(std::string s) {
    s = trim(s);
    if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\'')))
        return s.substr(1, s.size() - 2);
    return s;
}
// The whole text as a number, with one plus sign allowed, whatever the locale.
template<class T, class Format>
bool parse(const std::string &s, T &v, Format format) {
    const char *start = s.data(), *end = start + s.size();
    if (s.starts_with('+') && !s.starts_with("+-")) ++start;
    const auto done = std::from_chars(start, end, v, format);
    return done.ec == std::errc() && done.ptr == end;
}
bool number(std::string s, uint64_t &v, int base = 0) {
    s = trim(s);
    if (base == 0 && s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s.erase(0, 2);
        base = 16;
    }
    if (base == 0) base = 10;
    return parse(s, v, base);
}
bool hex_digits(const std::string &s) {
    return std::ranges::all_of(s, [](unsigned char c) { return std::isxdigit(c); });
}
bool address(std::string s, uint32_t &out) {
    if (s.starts_with("0x") || s.starts_with("0X")) s.erase(0, 2);
    uint64_t v;
    if (!hex_digits(s) || !number(s, v, 16) || v > UINT32_MAX) return false;
    out = (uint32_t)v;
    return true;
}
bool mod_path(const std::string &dir, std::string s, std::string &out) {
    std::replace(s.begin(), s.end(), '\\', '/');
    fs::path p(s);
    if (s.empty() || s.front() == '/' || s.find(':') != std::string::npos || s.find('\0') != std::string::npos ||
        std::find(p.begin(), p.end(), "..") != p.end())
        return false;
    out = (fs::path(dir) / p).lexically_normal().string();
    return true;
}
bool parse_bytes(std::string v, std::vector<uint8_t> &b) {
    v = unquote(trim(v));
    std::string digits;
    for (char c : v)
        if (!std::isspace((unsigned char)c)) digits += c;
    if (digits.empty() || digits.size() % 2) return false;
    for (size_t i = 0; i < digits.size(); i += 2) {
        auto hex = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        int a = hex(digits[i]), z = hex(digits[i + 1]);
        if (a < 0 || z < 0) return false;
        b.push_back((a << 4) | z);
    }
    return true;
}
bool patch_value(std::string s, std::vector<uint8_t> &b) {
    s = trim(s);
    for (const char *type : {"u8:", "u16:", "u32:"})
        if (s.rfind(type, 0) == 0) {
            unsigned bits = type[1] == '8' ? 8 : type[1] == '1' ? 16 : 32;
            uint64_t v;
            if (!number(s.substr(strlen(type)), v) || v > ((uint64_t(1) << bits) - 1)) return false;
            for (int i = bits - 8; i >= 0; i -= 8) b.push_back((v >> i) & 255);
            return true;
        }
    if (s.rfind("f32:", 0) == 0) {
        float f;
        if (s.ends_with(')') || !parse(trim(s.substr(4)), f, std::chars_format::general)) // As in nan(1).
            return false;
        uint32_t v = std::bit_cast<uint32_t>(f);
        for (int i = 24; i >= 0; i -= 8) b.push_back(v >> i);
        return true;
    }
    return parse_bytes(s, b);
}
bool valid_package(const std::string &s) {
    return !s.empty() && s.size() <= 64 && s.front() != '-' &&
           std::ranges::all_of(s, [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; });
}
bool valid_version(const std::string &s) {
    int parts = 0;
    for (size_t at = 0; at <= s.size(); ++parts) {
        const auto part = s.substr(at, s.find('.', at) - at);
        if (part.empty() || part.size() > 9 || (part.size() > 1 && part[0] == '0') ||
            !std::ranges::all_of(part, [](char c) { return c >= '0' && c <= '9'; }))
            return false;
        at += part.size() + 1;
    }
    return parts == 3;
}
// A decimal number, as the recompiler reads it too.
bool valid_preset(const std::string &name, const std::string &value) {
    double v;
    return name.size() > 1 && name.front() == '$' &&
           std::ranges::all_of(name.substr(1),
                               [](unsigned char c) { return c < 128 && (std::isalnum(c) || c == '_'); }) &&
           !value.empty() && (value.front() == '-' || std::isdigit((unsigned char)value.front())) &&
           value.find_first_not_of("0123456789+-.eE") == std::string::npos &&
           parse(value, v, std::chars_format::general);
}
} // namespace
bool parse_manifest(const std::string &path, const std::string &dir, Mod &out, std::string &error) {
    std::ifstream f(path);
    if (!f) {
        error = "cannot open manifest";
        return false;
    }
    Mod m;
    m.dir = dir;
    m.id = fs::path(dir).filename().string();
    m.name = m.id;
    enum { Other, ModSection, Patches, Hooks, Presets } section = Other;
    std::string line;
    size_t lineno = 0;
    while (std::getline(f, line)) {
        ++lineno;
        char quote = 0;
        for (size_t i = 0; i < line.size(); ++i) {
            if (quote) {
                if (line[i] == quote) quote = 0;
            } else if (line[i] == '"' || line[i] == '\'') {
                quote = line[i];
            } else if (line[i] == '#') {
                line.erase(i);
                break;
            }
        }
        line = trim(line);
        if (line.empty()) continue;
        if (line.front() == '[' && line.back() == ']') {
            auto sec = trim(line.substr(1, line.size() - 2));
            section = sec == "mod"            ? ModSection
                      : sec == "code_hooks"   ? Hooks
                      : sec == "data_patches" ? Patches
                      : sec == "presets"      ? Presets
                                              : Other;
            continue;
        }
        auto eq = line.find('=');
        if (eq == std::string::npos) {
            error = "invalid line " + std::to_string(lineno);
            return false;
        }
        auto key = trim(line.substr(0, eq)), val = trim(line.substr(eq + 1));
        if (section == Patches || section == Hooks) {
            uint32_t addr;
            if (!address(key, addr)) {
                error = "invalid address at line " + std::to_string(lineno);
                return false;
            }
            if (section == Hooks) {
                if (trim(unquote(val)).empty()) {
                    error = "missing hook label at line " + std::to_string(lineno);
                    return false;
                }
                m.code_hooks.push_back(addr);
                continue;
            }
            DataPatch p{addr, {}};
            if (!patch_value(val, p.bytes)) {
                error = "invalid patch value at line " + std::to_string(lineno);
                return false;
            }
            m.data_patches.push_back(std::move(p));
            continue;
        }
        if (section == Presets) {
            if (!valid_preset(key, val) || !m.presets.emplace(key, val).second) {
                error = "invalid preset at line " + std::to_string(lineno);
                return false;
            }
            continue;
        }
        if (section != ModSection) continue;
        auto s = unquote(val);
        uint64_t n = 0;
        if (key == "name") m.name = s;
        else if (key == "id" || key == "version") {
            if (!(key == "id" ? valid_package(s) : valid_version(s))) {
                error = "invalid " + key;
                return false;
            }
            (key == "id" ? m.package : m.version) = s;
        } else if (key == "enabled") {
            if (val != "true" && val != "false") {
                error = "invalid enabled value";
                return false;
            }
            m.enabled = val == "true";
        } else if (key == "priority") {
            try {
                size_t z = 0;
                long long v = std::stoll(val, &z, 10);
                if (z != val.size() || v < INT32_MIN || v > INT32_MAX) {
                    error = "invalid priority";
                    return false;
                }
                m.priority = (int32_t)v;
            } catch (const std::exception &) {
                error = "invalid priority";
                return false;
            }
        } else if (key == "refresh_hz") {
            if (!number(val, n) || n > UINT32_MAX) {
                error = "invalid refresh_hz";
                return false;
            }
            m.refresh_hz = (uint32_t)n;
        } else if (key == "title_ids") {
            val = trim(val);
            if (val.size() >= 2 && val.front() == '[' && val.back() == ']') val = val.substr(1, val.size() - 2);
            std::stringstream ss(val);
            std::string item;
            while (std::getline(ss, item, ',')) {
                item = unquote(item);
                if (item.rfind("0x", 0) == 0 || item.rfind("0X", 0) == 0) item.erase(0, 2);
                if (item.size() != 16 || !hex_digits(item) || !number(item, n, 16)) {
                    error = "invalid title_ids";
                    return false;
                }
                m.title_ids.push_back(n);
            }
        } else if (key == "plugin") {
            if (!mod_path(dir, s, m.plugin_path)) {
                error = "invalid plugin path";
                return false;
            }
        } else if (key == "programs" || key == "patches" || key == "code_hooks") {
            if (val.starts_with('[') && val.ends_with(']')) val = trim(val.substr(1, val.size() - 2));
            else if (val.starts_with('[') || val.ends_with(']')) {
                error = "invalid " + key + " list";
                return false;
            }
            if (val.empty() || val.back() == ',') {
                error = "empty item in " + key;
                return false;
            }
            std::stringstream items(val);
            std::string item;
            while (std::getline(items, item, ',')) {
                item = unquote(item);
                if (key == "programs") {
                    if (item.size() != 64 ||
                        !std::ranges::all_of(item, [](unsigned char c) { return std::isxdigit(c); })) {
                        error = "invalid programs hash";
                        return false;
                    }
                    std::ranges::transform(item, item.begin(), [](unsigned char c) { return std::tolower(c); });
                    m.programs.push_back(std::move(item));
                } else if (key == "patches") {
                    std::string path;
                    if (!mod_path(dir, item, path)) {
                        error = "invalid patch path";
                        return false;
                    }
                    m.patches.push_back(std::move(path));
                } else {
                    uint32_t addr;
                    if (!address(item, addr)) {
                        error = "invalid code_hooks address";
                        return false;
                    }
                    m.code_hooks.push_back(addr);
                }
            }
        }
    }
    std::sort(m.code_hooks.begin(), m.code_hooks.end());
    m.code_hooks.erase(std::unique(m.code_hooks.begin(), m.code_hooks.end()), m.code_hooks.end());
    out = std::move(m);
    error.clear();
    return true;
}
std::string default_mods_dir(const std::string &nand_root) {
    const char *p = std::getenv("RECOMP_MODS_DIR");
    if (p && *p) return p;
    return nand_root.empty() ? std::string() : nand_root + "/mods";
}
std::vector<Mod> discover_all_mods(const std::string &root, std::vector<std::string> *warnings) {
    std::vector<Mod> out;
    std::error_code ec;
    for (fs::directory_iterator i(root, ec), end; i != end && !ec; i.increment(ec)) {
        if (!i->is_directory(ec)) continue;
        auto d = i->path();
        auto mf = d / "mod.toml";
        if (!fs::is_regular_file(mf, ec)) {
            ec.clear();
            continue;
        }
        Mod m;
        std::string error;
        if (!parse_manifest(mf.string(), d.string(), m, error)) {
            auto message = "mods: skipping " + mf.string() + ": " + error;
            if (warnings) warnings->push_back(message);
            else std::fprintf(stderr, "%s\n", message.c_str());
            continue;
        }
        auto content = d / "content";
        if (fs::is_directory(content, ec)) m.content_dir = content.string();
        ec.clear();
        out.push_back(std::move(m));
    }
    std::sort(out.begin(), out.end(),
              [](auto &a, auto &b) { return a.priority != b.priority ? a.priority < b.priority : a.id < b.id; });
    return out;
}

std::vector<Mod> discover_mods(const std::string &root, uint64_t title_id, const std::string &program_sha256) {
    auto out = discover_all_mods(root);
    std::erase_if(out, [title_id](const Mod &m) {
        return !m.enabled ||
               (title_id && std::find(m.title_ids.begin(), m.title_ids.end(), title_id) == m.title_ids.end());
    });
    std::erase_if(out, [&](const Mod &m) {
        if (m.programs.empty() || std::ranges::find(m.programs, program_sha256) != m.programs.end()) return false;
        std::fprintf(stderr, "mods: skipping %s: made for another version of this title\n", m.id.c_str());
        return true;
    });
    return out;
}

bool range_in_sections(const RecompSection *sections, uint32_t count, uint32_t addr, uint32_t len) {
    const uint64_t end = uint64_t(addr) + len;
    if (!sections || !len || end > (1ull << 32)) return false;
    for (uint32_t i = 0; i < count; ++i) {
        const auto &s = sections[i];
        if (addr >= s.addr && end <= uint64_t(s.addr) + s.size) return true;
    }
    return false;
}

size_t apply_data_patches(const std::vector<Mod> &mods, const RecompBundle &bundle, uint8_t *mem,
                          std::vector<std::string> *warnings) {
    size_t applied = 0;
    for (const auto &mod : mods) {
        for (const auto &patch : mod.data_patches) {
            if (!mem || patch.bytes.size() > UINT32_MAX ||
                !range_in_sections(bundle.sections, bundle.section_count, patch.addr, patch.bytes.size())) {
                char detail[96];
                std::snprintf(detail, sizeof detail, "invalid patch at 0x%08x (%zu bytes)", patch.addr,
                              patch.bytes.size());
                auto message = mod.id + ": " + detail;
                if (warnings) warnings->push_back(message);
                else std::fprintf(stderr, "mods: %s\n", message.c_str());
                continue;
            }
            std::memcpy(mem + patch.addr, patch.bytes.data(), patch.bytes.size());
            ++applied;
        }
    }
    return applied;
}

namespace {
// The clock is shared. Removing a title restores the most recent remaining request.
std::mutex refresh_lock;
std::vector<std::pair<const Session *, uint32_t>> requests;
uint32_t original_hz;

void refresh(const Session *session, bool active, uint32_t hz = 0) {
    std::lock_guard lock(refresh_lock);
    if (requests.empty()) {
        if (!active) return;
        original_hz = guest_clock::refresh_hz_from_env() ? guest_clock::refresh_override_hz() : 0;
    }
    std::erase_if(requests, [session](auto &r) { return r.first == session; });
    if (active) requests.emplace_back(session, hz);
    guest_clock::set_refresh_hz(requests.empty() ? original_hz : requests.back().second);
}

// What a plugin's host_ctx points to.
struct Plugin {
    Session *session;
    RecompModHost host;
};

struct InputListener {
    const Plugin *plugin;
    uint64_t title;
    RecompModInputCallback fn;
    void *user;
    // What it was told, for whoever holds dispatch_lock.
    std::vector<std::pair<uint32_t, uint32_t>> held;
    bool captured = false;
};
// Held while callbacks run, so that shutdown waits for them. Taken before a session's lock, and that before
// input_lock, under which no callback runs: a callback may use the host table.
std::recursive_mutex dispatch_lock;
bool mouse_captured; // under dispatch_lock
std::mutex input_lock;
std::vector<std::shared_ptr<InputListener>> listeners;
std::vector<std::pair<const Plugin *, uint64_t>> captures;

void set_capture(const Plugin *plugin, uint64_t title, bool on) {
    std::lock_guard lock(input_lock);
    std::erase_if(captures, [plugin](auto &c) { return c.first == plugin; });
    if (on) captures.emplace_back(plugin, title);
}

// Forgets the input requests of the plugins that match. The caller holds dispatch_lock.
template<typename Match>
void drop_input(Match match) {
    std::lock_guard lock(input_lock);
    std::erase_if(listeners, [&](auto &l) { return match(l->plugin); });
    std::erase_if(captures, [&](auto &c) { return match(c.first); });
}

// Lets go of what the plugins of other titles hold, and tells those of the shown one of a capture that
// began before it was shown. The caller holds dispatch_lock.
std::vector<std::shared_ptr<InputListener>> settle_input(uint64_t shown_title) {
    std::vector<std::shared_ptr<InputListener>> current;
    {
        std::lock_guard lock(input_lock);
        current = listeners;
    }
    const bool wanted = wants_mouse(shown_title);
    for (const auto &l : current) {
        const bool shown = l->title == shown_title;
        if (!shown)
            for (const auto &[type, code] : std::exchange(l->held, {})) {
                const RecompModInput release{type, code, false, 0, 0};
                l->fn(&release, l->user);
            }
        if (shown ? mouse_captured && wanted && !l->captured : l->captured) {
            l->captured = shown;
            const RecompModInput input{RECOMP_MOD_MOUSE_CAPTURED, 0, shown, 0, 0};
            l->fn(&input, l->user);
        }
    }
    return current;
}
} // namespace

void show_title(uint64_t shown_title) {
    std::lock_guard lock(dispatch_lock);
    settle_input(shown_title);
}

bool dispatch_input(uint64_t shown_title, const RecompModInput &input) {
    std::lock_guard lock(dispatch_lock);
    const auto current = settle_input(shown_title);
    if (input.type == RECOMP_MOD_MOUSE_CAPTURED) mouse_captured = input.down;
    bool taken = false;
    for (const auto &l : current) {
        if (l->title != shown_title) continue;
        if (input.type == RECOMP_MOD_KEY || input.type == RECOMP_MOD_MOUSE_BUTTON) {
            const bool was_held = std::erase(l->held, std::pair{input.type, input.code});
            if (input.down) l->held.emplace_back(input.type, input.code);
            else if (!was_held) continue;
        } else if (input.type == RECOMP_MOD_MOUSE_CAPTURED) {
            if (std::exchange(l->captured, input.down) == input.down) continue;
        } else if (input.type == RECOMP_MOD_MOUSE_MOVE && !l->captured) {
            continue;
        }
        taken |= l->fn(&input, l->user);
    }
    return taken;
}

bool wants_mouse(uint64_t shown_title) {
    std::lock_guard lock(input_lock);
    return std::ranges::any_of(captures, [&](auto &c) { return c.second == shown_title; });
}

struct Session::State {
    const RecompBundle &bundle;
    uint8_t *mem;
    std::vector<Mod> mods;
    std::deque<Plugin> plugins; // which keep their addresses
    std::vector<decltype(&recomp_mod_shutdown)> shutdowns;
    std::mutex lock;
    std::vector<std::pair<RecompModVblankCallback, void *>> callbacks;
    struct InstalledHook {
        const RecompHook *entry;
        ppc_func_t *previous;
    };
    std::vector<InstalledHook> installed;
    bool stopped = false;
    size_t dispatches = 0;
    bool initializing = false;
    std::optional<uint32_t> pending_hz;
    ppc_func_t **table = nullptr;
    uint32_t base = 0, size = 0;

    void finish_shutdown() {
        for (auto it = shutdowns.rbegin(); it != shutdowns.rend(); ++it) (*it)();
    }

    State(const RecompBundle &bundle, uint8_t *mem, std::vector<Mod> mods)
        : bundle(bundle), mem(mem), mods(std::move(mods)) {}

    uint8_t *checked(uint32_t addr, uint32_t len) {
        return mem && range_in_sections(bundle.sections, bundle.section_count, addr, len) ? mem + addr : nullptr;
    }
};

Session::Session() = default;
Session::~Session() { shutdown(); }

void Session::activate_for_bundle(const RecompBundle &bundle, uint8_t *mem, ppc_func_t **table, uint32_t base,
                                  uint32_t size, std::vector<Mod> mods) {
    shutdown();
    state = std::make_unique<State>(bundle, mem, std::move(mods));
    auto &s = *state;
    s.table = table;
    s.base = base;
    s.size = size;
    const RecompModHost host = {
        RECOMP_MOD_ABI_VERSION,
        sizeof(RecompModHost),
        bundle.title_id,
        bundle.mem_base,
        nullptr,
        [](void *ctx, uint32_t addr, void *dst, uint32_t len) {
            auto src = static_cast<Plugin *>(ctx)->session->state->checked(addr, len);
            if (!src || !dst) return false;
            std::memcpy(dst, src, len);
            return true;
        },
        [](void *ctx, uint32_t addr, const void *src, uint32_t len) {
            auto dst = static_cast<Plugin *>(ctx)->session->state->checked(addr, len);
            if (!src || !dst) return false;
            std::memcpy(dst, src, len);
            return true;
        },
        [](void *ctx, PPCContext *c, uint32_t addr) {
            auto &s = *static_cast<Plugin *>(ctx)->session->state;
            if (!c || !s.table || addr < s.base || (addr & 3) || (addr - s.base) / 4 >= s.size / 4) return false;
            auto fn = s.table[(addr - s.base) / 4];
            if (!fn) return false;
            fn(c);
            return true;
        },
        [](void *ctx, const char *name) -> uint32_t {
            auto &b = static_cast<Plugin *>(ctx)->session->state->bundle;
            for (uint32_t i = 0; name && i < b.link_count; ++i)
                if (!std::strcmp(b.links[i].name, name)) return b.links[i].addr;
            return 0;
        },
        [](void *ctx, uint32_t hz) {
            auto session = static_cast<Plugin *>(ctx)->session;
            auto &s = *session->state;
            std::lock_guard lock(s.lock);
            if (s.initializing) s.pending_hz = hz;
            else if (!s.stopped) refresh(session, true, hz);
        },
        [](void *ctx, RecompModVblankCallback fn, void *user) {
            auto &s = *static_cast<Plugin *>(ctx)->session->state;
            std::lock_guard lock(s.lock);
            if (!fn || s.stopped) return false;
            s.callbacks.emplace_back(fn, user);
            return true;
        },
        [](void *, const char *message) {
            if (message) std::fprintf(stderr, "mods: %s\n", message);
        },
        [](void *ctx, uint32_t addr, ppc_func_t *replacement, ppc_func_t **out_orig) {
            auto plugin = static_cast<Plugin *>(ctx);
            if (!plugin || !plugin->session->state) return false;
            auto &s = *plugin->session->state;
            std::lock_guard lock(s.lock);
            const auto &b = s.bundle;
            if (!s.initializing || s.stopped || !replacement || !b.hooks || !b.hook_count) return false;
            const auto end = b.hooks + b.hook_count;
            auto entry = std::lower_bound(b.hooks, end, addr,
                                          [](const RecompHook &hook, uint32_t value) { return hook.addr < value; });
            if (entry == end || entry->addr != addr || !entry->slot || !entry->orig) return false;
            s.installed.push_back({entry, *entry->slot});
            if (out_orig) *out_orig = *entry->slot;
            *entry->slot = replacement;
            return true;
        },
        [](void *ctx, RecompModInputCallback fn, void *user) {
            auto plugin = static_cast<Plugin *>(ctx);
            auto &s = *plugin->session->state;
            std::lock_guard lock(s.lock);
            if (!fn || s.stopped) return false;
            std::lock_guard input(input_lock);
            listeners.push_back(std::make_shared<InputListener>(plugin, s.bundle.title_id, fn, user));
            return true;
        },
        [](void *ctx, bool capture) {
            auto plugin = static_cast<Plugin *>(ctx);
            auto &s = *plugin->session->state;
            std::lock_guard lock(s.lock);
            if (!s.stopped) set_capture(plugin, s.bundle.title_id, capture);
        }};

    if (!guest_clock::refresh_hz_from_env()) {
        for (auto it = s.mods.rbegin(); it != s.mods.rend(); ++it)
            if (it->refresh_hz) {
                refresh(this, true, it->refresh_hz);
                break;
            }
    }
    reapply_patches();
    for (auto &mod : s.mods) {
        if (mod.plugin_path.empty()) continue;
        // As with program bundles, keep the library mapped for the host's lifetime.
        void *lib = platform::library_open(mod.plugin_path);
        auto init = lib ? reinterpret_cast<decltype(&recomp_mod_init)>(platform::library_symbol(lib, "recomp_mod_init"))
                        : nullptr;
        if (!init) {
            std::fprintf(stderr, "mods: cannot load %s: %s\n", mod.plugin_path.c_str(),
                         platform::library_error().c_str());
            continue;
        }
        // Publish a plugin's requests only if it accepts the host ABI.
        std::unique_lock lock(s.lock);
        const auto before = s.callbacks.size();
        const auto hooks_before = s.installed.size();
        auto &plugin = s.plugins.emplace_back(Plugin{this, host});
        plugin.host.host_ctx = &plugin;
        s.initializing = true;
        s.pending_hz.reset();
        lock.unlock();
        bool accepted = init(&plugin.host);
        if (!accepted) {
            std::lock_guard dispatch(dispatch_lock);
            drop_input([&](const Plugin *p) { return p == &plugin; });
        }
        lock.lock();
        s.initializing = false;
        if (!accepted) {
            s.callbacks.resize(before);
            while (s.installed.size() > hooks_before) {
                auto &hook = s.installed.back();
                *hook.entry->slot = hook.previous;
                s.installed.pop_back();
            }
            std::fprintf(stderr, "mods: %s rejected initialization\n", mod.plugin_path.c_str());
            continue;
        }
        if (s.pending_hz) refresh(this, true, *s.pending_hz);
        lock.unlock();
        if (auto fn = platform::library_symbol(lib, "recomp_mod_shutdown"))
            s.shutdowns.push_back(reinterpret_cast<decltype(&recomp_mod_shutdown)>(fn));
    }
}

void Session::reapply_patches() { apply_data_patches(state->mods, state->bundle, state->mem); }

void Session::on_vblank(uint64_t frame) {
    if (!state) return;
    decltype(state->callbacks) callbacks;
    {
        std::lock_guard lock(state->lock);
        if (state->callbacks.empty()) return;
        callbacks = state->callbacks;
        ++state->dispatches;
    }
    for (auto [fn, user] : callbacks) fn(frame, user);
    std::unique_lock lock(state->lock);
    if (--state->dispatches == 0 && state->stopped) {
        lock.unlock();
        state->finish_shutdown();
    }
}

void Session::shutdown() {
    if (!state) return;
    {
        std::scoped_lock lock(dispatch_lock, state->lock);
        if (state->stopped) return;
        state->stopped = true;
        drop_input([this](const Plugin *p) { return p->session == this; });
        state->callbacks.clear();
        for (const auto &hook : state->installed) *hook.entry->slot = hook.entry->orig;
        state->installed.clear();
        refresh(this, false);
        // A callback may itself trigger process exit. Let the last dispatch
        // finish before plugins free their callback data, without blocking exit.
        if (state->dispatches) return;
    }
    state->finish_shutdown();
}
} // namespace mods
