#include "mods.h"
#include <algorithm>
#include <bit>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>

namespace fs = std::filesystem;
namespace mods {
namespace {
std::string trim(std::string s) {
  auto ws = [](unsigned char c) { return std::isspace(c); };
  while (!s.empty() && ws(s.front()))
    s.erase(s.begin());
  while (!s.empty() && ws(s.back()))
    s.pop_back();
  return s;
}
std::string unquote(std::string s) {
  s = trim(s);
  if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') ||
                        (s.front() == '\'' && s.back() == '\'')))
    return s.substr(1, s.size() - 2);
  return s;
}
bool number(std::string s, uint64_t &v, int base = 0) {
  s = trim(s);
  if (s.empty() || s.front() == '-')
    return false;
  if (base == 0 && s.size() > 2 && s[0] == '0' &&
      (s[1] == 'x' || s[1] == 'X')) {
    s.erase(0, 2);
    base = 16;
  }
  if (base == 0)
    base = 10;
  try {
    size_t n = 0;
    v = std::stoull(s, &n, base);
    return n == s.size();
  } catch (...) {
    return false;
  }
}
bool parse_bytes(std::string v, std::vector<uint8_t> &b) {
  v = unquote(trim(v));
  std::string digits;
  for (char c : v)
    if (!std::isspace((unsigned char)c))
      digits += c;
  if (digits.empty() || digits.size() % 2)
    return false;
  for (size_t i = 0; i < digits.size(); i += 2) {
    auto hex = [](char c) -> int {
      if (c >= '0' && c <= '9')
        return c - '0';
      if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
      if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
      return -1;
    };
    int a = hex(digits[i]), z = hex(digits[i + 1]);
    if (a < 0 || z < 0)
      return false;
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
      if (!number(s.substr(strlen(type)), v) || v > ((uint64_t(1) << bits) - 1))
        return false;
      for (int i = bits - 8; i >= 0; i -= 8)
        b.push_back((v >> i) & 255);
      return true;
    }
  if (s.rfind("f32:", 0) == 0) {
    try {
      size_t n = 0;
      float f = std::stof(trim(s.substr(4)), &n);
      if (n != trim(s.substr(4)).size())
        return false;
      uint32_t v = std::bit_cast<uint32_t>(f);
      for (int i = 24; i >= 0; i -= 8)
        b.push_back(v >> i);
      return true;
    } catch (...) {
      return false;
    }
  }
  return parse_bytes(s, b);
}
} // namespace
bool parse_manifest(const std::string &path, const std::string &dir, Mod &out,
                    std::string &error) {
  std::ifstream f(path);
  if (!f) {
    error = "cannot open manifest";
    return false;
  }
  Mod m;
  m.dir = dir;
  m.id = fs::path(dir).filename().string();
  m.name = m.id;
  enum { Other, ModSection, Patches } section = Other;
  std::string line;
  size_t lineno = 0;
  while (std::getline(f, line)) {
    ++lineno;
    auto hash = line.find('#');
    if (hash != std::string::npos)
      line.erase(hash);
    line = trim(line);
    if (line.empty())
      continue;
    if (line.front() == '[' && line.back() == ']') {
      auto sec = trim(line.substr(1, line.size() - 2));
      section = sec == "mod"            ? ModSection
                : sec == "data_patches" ? Patches
                                        : Other;
      continue;
    }
    auto eq = line.find('=');
    if (eq == std::string::npos) {
      error = "invalid line " + std::to_string(lineno);
      return false;
    }
    auto key = trim(line.substr(0, eq)), val = trim(line.substr(eq + 1));
    if (section == Patches) {
      uint64_t addr;
      std::string a = key;
      if (a.rfind("0x", 0) == 0 || a.rfind("0X", 0) == 0)
        a.erase(0, 2);
      if (!number(a, addr, 16) || addr > UINT32_MAX) {
        error = "invalid patch address at line " + std::to_string(lineno);
        return false;
      }
      DataPatch p{(uint32_t)addr, {}};
      if (!patch_value(val, p.bytes)) {
        error = "invalid patch value at line " + std::to_string(lineno);
        return false;
      }
      m.data_patches.push_back(std::move(p));
      continue;
    }
    if (section != ModSection)
      continue;
    auto s = unquote(val);
    uint64_t n = 0;
    if (key == "name")
      m.name = s;
    else if (key == "enabled") {
      if (val != "true" && val != "false") {
        error = "invalid enabled value";
        return false;
      }
      m.enabled = val == "true";
    } else if (key == "priority") {
      try {
        size_t z = 0;
        long long v = std::stoll(val, &z, 10);
        if (z != val.size() || v < INT32_MIN || v > INT32_MAX)
          throw 1;
        m.priority = (int32_t)v;
      } catch (...) {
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
      if (val.size() >= 2 && val.front() == '[' && val.back() == ']')
        val = val.substr(1, val.size() - 2);
      std::stringstream ss(val);
      std::string item;
      while (std::getline(ss, item, ',')) {
        item = unquote(item);
        if (item.rfind("0x", 0) == 0 || item.rfind("0X", 0) == 0)
          item.erase(0, 2);
        if (item.size() != 16 || !number(item, n, 16)) {
          error = "invalid title_ids";
          return false;
        }
        m.title_ids.push_back(n);
      }
    } else if (key == "plugin") {
      fs::path p(s);
      if (p.is_absolute()) {
        error = "plugin path must be relative";
        return false;
      }
      for (const auto &part : p)
        if (part == "..") {
          error = "plugin path contains ..";
          return false;
        }
      m.plugin_path = (fs::path(dir) / p).lexically_normal().string();
    }
  }
  out = std::move(m);
  error.clear();
  return true;
}
std::string default_mods_dir(const std::string &nand_root) {
  const char *p = std::getenv("RECOMP_MODS_DIR");
  if (p && *p)
    return p;
  return nand_root.empty() ? std::string() : nand_root + "/mods";
}
std::vector<Mod> discover_mods(const std::string &root, uint64_t title_id) {
  std::vector<Mod> out;
  std::error_code ec;
  for (fs::directory_iterator i(root, ec), end; i != end && !ec;
       i.increment(ec)) {
    if (!i->is_directory(ec))
      continue;
    auto d = i->path();
    auto mf = d / "mod.toml";
    if (!fs::is_regular_file(mf, ec)) {
      ec.clear();
      continue;
    }
    Mod m;
    std::string error;
    if (!parse_manifest(mf.string(), d.string(), m, error))
      continue;
    if (!m.enabled ||
        (title_id && std::find(m.title_ids.begin(), m.title_ids.end(),
                               title_id) == m.title_ids.end()))
      continue;
    auto content = d / "content";
    if (fs::is_directory(content, ec))
      m.content_dir = content.string();
    ec.clear();
    out.push_back(std::move(m));
  }
  std::sort(out.begin(), out.end(), [](auto &a, auto &b) {
    return a.priority != b.priority ? a.priority < b.priority : a.id < b.id;
  });
  return out;
}
} // namespace mods
