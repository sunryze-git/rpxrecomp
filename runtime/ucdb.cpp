#include "ucdb.h"
#include "platform.h"
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

// The built-in factory state, used for items no file provides: the console as the system titles
// expect it (set up, EULA accepted, English, USA) and the settings the runtime itself keeps.
using Default = UcDb::Setting;

const std::vector<Default> &defaults() {
    static const std::vector<Default> table = {
        {"cafe.initial_launch", UcType::UnsignedByte, {2}},
        {"cafe.eula_agree", UcType::UnsignedByte, {1}},
        {"cafe.language", UcType::UnsignedInt, {0, 0, 0, 1}},
        {"cafe.cntry_reg", UcType::UnsignedInt, {0, 0, 0, 49}},
        {"caffeine.version", UcType::UnsignedShort, {0, 1}},
        {"eco.enable", UcType::UnsignedInt, {0, 0, 0, 0}},
        {"eco.max_on_time", UcType::UnsignedInt, {0, 0, 0, 0}},
        {"eco.default_off_time", UcType::UnsignedInt, {0, 0, 0, 0}},
        {"eco.wd_disable", UcType::UnsignedInt, {0, 0, 0, 0}},
        // Dim after 5 minutes and power down after an hour of inactivity.
        {"im_cfg.inactive_seconds", UcType::UnsignedInt, {0, 0, 0, 0}},
        {"im_cfg.dim_enable", UcType::UnsignedInt, {0, 0, 0, 1}},
        {"im_cfg.dim_seconds", UcType::UnsignedInt, {0, 0, 0x01, 0x2C}},
        {"im_cfg.apd_enable", UcType::UnsignedInt, {0, 0, 0, 1}},
        {"im_cfg.apd_seconds", UcType::UnsignedInt, {0, 0, 0x0E, 0x10}},
        {"im_cfg.reset_enable", UcType::UnsignedInt, {0, 0, 0, 0}},
        {"DRCCfg.messageLED", UcType::UnsignedInt, {0, 0, 0, 1}},
        {"DRCCfg.audioMode", UcType::UnsignedInt, {0, 0, 0, 2}},
        {"DRCCfg.rumble", UcType::UnsignedInt, {0, 0, 0, 1}},
    };
    return table;
}

const Default *default_of(const std::string &name) {
    for (const Default &entry : defaults())
        if (name == entry.name) return &entry;
    return nullptr;
}

// The root keys whose file lies in config, the others are in proc/prefs (the dump's SLC).
bool in_config_directory(const std::string &root_key) {
    return root_key == "eco" || root_key == "rtc" || root_key == "sys_prod" || root_key == "system";
}

const char *const kTypeNames[] = {nullptr, "unsignedByte", "unsignedShort", "unsignedInt", "signedInt",
                                  "float", "string",       "hexBinary",     "complex"};

const char *type_name(UcType type) {
    return (uint32_t)type <= (uint32_t)UcType::Complex ? kTypeNames[(uint32_t)type] : nullptr;
}

UcType type_from_name(const std::string &name) {
    for (uint32_t type = 1; type <= (uint32_t)UcType::Complex; type++)
        if (name == kTypeNames[type]) return (UcType)type;
    return UcType::None;
}

UcType node_type(const UcNode &node) {
    const std::string *name = node.attribute("type");
    return name ? type_from_name(*name) : UcType::None;
}

// Width of the integer types; zero for the others.
uint32_t integer_width(UcType type) {
    switch (type) {
    case UcType::UnsignedByte: return 1;
    case UcType::UnsignedShort: return 2;
    case UcType::UnsignedInt:
    case UcType::SignedInt:
    case UcType::Float: return 4;
    default: return 0;
    }
}

bool is_name_char(char letter) { return isalnum((unsigned char)letter) || letter == '_'; }

bool is_space(char letter) { return letter == ' ' || letter == '\n' || letter == '\t' || letter == '\r'; }

bool all_space(const std::string &text) { return std::all_of(text.begin(), text.end(), is_space); }

std::string indent(int depth) { return std::string(2 * (size_t)depth, ' '); }

// ---- XML text ----

std::string unescape(const std::string &text) {
    std::string out;
    for (size_t i = 0; i < text.size(); i++) {
        if (text[i] != '&') {
            out += text[i];
            continue;
        }
        size_t end = text.find(';', i);
        std::string entity = end == std::string::npos ? "" : text.substr(i + 1, end - i - 1);
        if (entity == "amp") out += '&';
        else if (entity == "lt") out += '<';
        else if (entity == "gt") out += '>';
        else if (entity == "quot") out += '"';
        else if (entity == "apos") out += '\'';
        else if (entity.size() > 1 && entity[0] == '#')
            out += (char)strtoul(entity.c_str() + (entity[1] == 'x' ? 2 : 1), nullptr, entity[1] == 'x' ? 16 : 10);
        else {
            out += '&';
            continue;
        }
        i = end;
    }
    return out;
}

std::string escape(const std::string &text) {
    std::string out;
    for (char letter : text) {
        if (letter == '&') out += "&amp;";
        else if (letter == '<') out += "&lt;";
        else if (letter == '>') out += "&gt;";
        else out += letter;
    }
    return out;
}

// Elements within elements. The guest writes these files, and parsing, writing and freeing a tree all
// recurse over it; the names of its items reach about half as deep.
constexpr int kMaxNesting = 64;

struct Parser {
    const std::string &text;
    size_t pos = 0;
    std::string error;

    bool fail(const char *what) {
        if (error.empty()) error = std::string(what) + " at offset " + std::to_string(pos);
        return false;
    }

    std::string whitespace() {
        size_t start = pos;
        while (pos < text.size() && is_space(text[pos])) pos++;
        return text.substr(start, pos - start);
    }

    bool lookat(const char *prefix) const { return text.compare(pos, strlen(prefix), prefix) == 0; }

    bool element(UcNode &node, int depth) {
        if (depth > kMaxNesting) return fail("elements nest too deeply");
        if (!lookat("<")) return fail("expected an element");
        pos++;
        size_t start = pos;
        while (pos < text.size() && is_name_char(text[pos])) pos++;
        if (pos == start) return fail("expected a name");
        node.name = text.substr(start, pos - start);
        // Start tags are written one way: single spaces, " />" for an empty element.
        while (lookat(" ")) {
            pos++;
            start = pos;
            while (pos < text.size() && is_name_char(text[pos])) pos++;
            std::string key = text.substr(start, pos - start);
            if (key.empty()) {
                if (!lookat("/>")) return fail("unsupported spacing in a tag");
                break;
            }
            if (!lookat("=\"")) return fail("expected an attribute value");
            pos += 2;
            size_t quote = text.find('"', pos);
            if (quote == std::string::npos) return fail("unterminated attribute");
            node.attributes.emplace_back(key, text.substr(pos, quote - pos));
            pos = quote + 1;
        }
        if (lookat("/>")) {
            if (text[pos - 1] != ' ') return fail("unsupported spacing in a tag");
            pos += 2;
            node.self_closing = true;
            return true;
        }
        if (!lookat(">")) return fail("unsupported start tag");
        pos++;
        start = pos;
        size_t less = text.find('<', pos);
        if (less == std::string::npos) return fail("unterminated element");
        node.text = text.substr(start, less - start);
        node.empty_pair = node.text.empty() && lookat("</");
        pos = less;
        while (!lookat("</")) {
            if (!all_space(node.text)) return fail("text beside child elements");
            if (lookat("<!") || lookat("<?")) return fail("comments are not supported");
            auto child = std::make_unique<UcNode>();
            if (!element(*child, depth + 1)) return false;
            child->tail = whitespace();
            node.children.push_back(std::move(child));
        }
        std::string closing = "</" + node.name + ">";
        if (!lookat(closing.c_str())) return fail("mismatched end tag");
        pos += closing.size();
        return true;
    }
};

void write_node(const UcNode &node, std::string &out) {
    out.push_back('<');
    out.append(node.name);
    for (const auto &[key, value] : node.attributes) {
        out.push_back(' ');
        out.append(key);
        out.append("=\"");
        out.append(value);
        out.push_back('"');
    }
    if (node.self_closing) {
        out.append(" />");
    } else {
        out.push_back('>');
        out.append(node.text);
        for (const auto &child : node.children) write_node(*child, out);
        out.append("</");
        out.append(node.name);
        out.push_back('>');
    }
    out.append(node.tail);
}

// ---- Item values ----

std::string decimal(UcType type, const std::vector<uint8_t> &bytes, bool negative_style) {
    uint32_t width = integer_width(type), value = 0;
    for (uint32_t i = 0; i < width; i++) value = value << 8 | (i < bytes.size() ? bytes[i] : 0);
    char text[16];
    if (type == UcType::SignedInt || (negative_style && width == 4)) snprintf(text, sizeof text, "%d", (int32_t)value);
    else snprintf(text, sizeof text, "%u", value);
    return text;
}

// The bytes a node holds.
std::vector<uint8_t> node_bytes(const UcNode &node) {
    UcType type = node_type(node);
    std::string text = unescape(node.text);
    std::vector<uint8_t> bytes;
    if (uint32_t width = integer_width(type); width && type != UcType::Float) {
        uint32_t value = (uint32_t)strtoll(text.c_str(), nullptr, 10);
        for (uint32_t i = 0; i < width; i++) bytes.push_back(value >> (8 * (width - 1 - i)));
    } else if (type == UcType::Float) {
        float number = strtof(text.c_str(), nullptr);
        uint32_t bits;
        memcpy(&bits, &number, 4);
        for (int i = 3; i >= 0; i--) bytes.push_back(bits >> (8 * i));
    } else if (type == UcType::String) {
        bytes.assign(text.begin(), text.end());
    } else if (type == UcType::HexBinary) {
        auto nibble = [](char digit) {
            return isdigit((unsigned char)digit) ? digit - '0' : (tolower(digit) - 'a' + 10) & 0xF;
        };
        for (size_t i = 0; i + 1 < text.size(); i += 2) bytes.push_back(nibble(text[i]) << 4 | nibble(text[i + 1]));
    }
    return bytes;
}

// What a guest item's data becomes in a node of the given type and declared length.
std::vector<uint8_t> fit(UcType type, uint32_t length, const uint8_t *data, uint32_t size) {
    uint32_t width = integer_width(type);
    if (width) {
        std::vector<uint8_t> bytes(width);
        memcpy(bytes.data(), data, std::min(size, width));
        return bytes;
    }
    if (type == UcType::String) {
        // The length counts the terminating zero.
        uint32_t limit = length ? std::min(size, length - 1) : size;
        return std::vector<uint8_t>(data, data + strnlen((const char *)data, limit));
    }
    std::vector<uint8_t> bytes(data, data + size);
    if (length) bytes.resize(length);
    return bytes;
}

// The text of a value; the old text decides what the format leaves open (case of hexadecimal
// digits, a signed look for an unsigned integer, digits after the point).
std::string render(UcType type, const std::vector<uint8_t> &bytes, const std::string &old_text) {
    if (type == UcType::Float) {
        uint32_t bits = 0;
        for (size_t i = 0; i < 4 && i < bytes.size(); i++) bits = bits << 8 | bytes[i];
        float number;
        memcpy(&number, &bits, 4);
        size_t point = old_text.find('.');
        int places = point == std::string::npos ? 6 : (int)(old_text.size() - point - 1);
        char text[48];
        snprintf(text, sizeof text, "%.*f", places, number);
        return text;
    }
    if (integer_width(type)) return decimal(type, bytes, !old_text.empty() && old_text[0] == '-');
    if (type == UcType::String) return escape(std::string(bytes.begin(), bytes.end()));
    bool upper = old_text.find_first_of("ABCDEF") != std::string::npos;
    std::string text;
    for (uint8_t byte : bytes) {
        char pair[3];
        snprintf(pair, sizeof pair, upper ? "%02X" : "%02x", byte);
        text += pair;
    }
    return text;
}

// Stores a value in a leaf. In the console's files an item that was rewritten has a newline where
// the others have a trailing space; the same is done here (inferred from the files).
void set_value(UcNode &node, const std::vector<uint8_t> &bytes) {
    node.text = render(node_type(node), bytes, node.text);
    node.self_closing = node.text.empty() && !node.empty_pair;
    if (!node.tail.empty() && node.tail[0] == ' ') node.tail = "\n" + node.tail.substr(1);
}

UcNode *find_child(UcNode &parent, const std::string &name) {
    for (auto &child : parent.children)
        if (child->name == name) return child.get();
    return nullptr;
}

UcNode &add_child(UcNode &parent, int depth, const std::string &name) {
    auto child = std::make_unique<UcNode>();
    child->name = name;
    if (parent.children.empty()) {
        parent.self_closing = false;
        parent.text = " \n" + indent(depth);
        child->tail = " \n" + indent(depth - 1);
    } else {
        child->tail = parent.children.back()->tail;
        parent.children.back()->tail = " \n" + indent(depth);
    }
    parent.children.push_back(std::move(child));
    return *parent.children.back();
}

bool read_text(const std::string &path, std::string &text) {
    FILE *file = fopen(path.c_str(), "rb");
    if (!file) return false;
    char buffer[4096];
    size_t count;
    while ((count = fread(buffer, 1, sizeof buffer, file)) > 0) text.append(buffer, count);
    fclose(file);
    return true;
}

} // namespace

const std::string *UcNode::attribute(const char *key) const {
    for (const auto &[name, value] : attributes)
        if (name == key) return &value;
    return nullptr;
}

bool UcXml::parse(const std::string &text, UcXml &document, std::string &error) {
    Parser parser{text};
    for (;;) {
        parser.whitespace();
        if (parser.lookat("<?")) {
            size_t end = text.find("?>", parser.pos);
            if (end == std::string::npos) break;
            parser.pos = end + 2;
        } else {
            break;
        }
    }
    document.prolog = text.substr(0, parser.pos);
    document.root = UcNode{};
    bool ok = parser.element(document.root, 1);
    if (ok) {
        document.root.tail = parser.whitespace();
        if (parser.pos != text.size()) ok = parser.fail("text after the root element");
    }
    if (!ok) error = parser.error;
    return ok;
}

std::string UcXml::text() const {
    std::string out;
    out.reserve(4096);
    out.append(prolog);
    write_node(root, out);
    return out;
}

// "slc:cafe.language" is the item cafe.language in the SLC files. Another volume, such as
// "ram:rootflg", is kept in memory only.
struct UcDb::ItemName {
    std::string file_key; // names the file: the root key, with the volume of a non-SLC item
    std::string root_key;
    std::vector<std::string> path; // below the root
    std::string dotted;            // without the volume
    bool persistent = true;
    bool valid = false;
};

UcDb::ItemName UcDb::split(const std::string &name) {
    ItemName item;
    std::string rest = name;
    if (size_t colon = rest.find(':'); colon != std::string::npos) {
        std::string volume = rest.substr(0, colon);
        rest = rest.substr(colon + 1);
        if (volume != "slc") {
            item.persistent = false;
            item.file_key = volume + ":";
        }
    }
    item.dotted = rest;
    for (size_t start = 0; start <= rest.size();) {
        size_t end = rest.find('.', start);
        if (end == std::string::npos) end = rest.size();
        std::string part = rest.substr(start, end - start);
        if (part.empty() || !std::all_of(part.begin(), part.end(), is_name_char)) return item;
        if (item.root_key.empty()) item.root_key = part;
        else item.path.push_back(part);
        start = end + 1;
    }
    item.file_key += item.root_key;
    item.valid = true;
    return item;
}

UcDb::UcDb(std::string slc) : slc_(std::move(slc)) {}

UcDb::Stamp UcDb::stamp_of(const struct stat &info) {
    return {(uint64_t)info.st_ino, (int64_t)info.st_size, platform::modified_ns(info)};
}

UcDb::Stamp UcDb::stamp_of(const std::string &path) {
    struct stat info;
    return stat(path.c_str(), &info) == 0 ? stamp_of(info) : Stamp{};
}

UcDb::File &UcDb::open_file(const ItemName &item) {
    File &file = files_[item.file_key];
    // Another writer changed the file: read it again rather than write over the change.
    if (file.loaded && !file.path.empty() && !file.unsaved && stamp_of(file.path) != file.stamp) {
        file.document = UcXml{};
        file.loaded = file.present = false;
    }
    if (!file.loaded) {
        if (item.persistent && !slc_.empty())
            file.path =
                slc_ + (in_config_directory(item.root_key) ? "/config/" : "/proc/prefs/") + item.root_key + ".xml";
        load(file, item.root_key);
    }
    return file;
}

void UcDb::load(File &file, const std::string &root_key) {
    file.loaded = true;
    file.unreadable = false;
    std::string text, error;
    if (file.path.empty()) return;
    file.stamp = stamp_of(file.path);
    if (!read_text(file.path, text)) return;
    UcXml document;
    if (!UcXml::parse(text, document, error))
        fprintf(stderr, "UC: %s: %s; the file is not used\n", file.path.c_str(), error.c_str());
    else if (document.root.name != root_key)
        fprintf(stderr, "UC: %s: the root element is %s; the file is not used\n", file.path.c_str(),
                document.root.name.c_str());
    else {
        file.document = std::move(document);
        file.present = true;
        return;
    }
    file.unreadable = true;
}

void UcDb::create(File &file, const std::string &root_key, const char *access, bool factory) {
    file.document = UcXml{};
    file.document.prolog = "<?xml version=\"1.0\" encoding=\"utf-8\"?> \n";
    file.document.root.name = root_key;
    file.document.root.attributes = {{"type", "complex"}};
    if (access) file.document.root.attributes.emplace_back("access", access);
    file.document.root.tail = "\n";
    file.present = true;
    if (!factory || !file.defaulted) return;
    for (const Default &entry : defaults()) {
        ItemName item = split(entry.name);
        if (item.root_key != root_key) continue;
        UcNode &leaf = add_child(file.document.root, 1, item.path[0]);
        leaf.attributes = {
            {"type", type_name(entry.type)}, {"length", std::to_string(entry.bytes.size())}, {"access", "777"}};
        leaf.text = render(entry.type, entry.bytes, "");
    }
}

// Temporary file, then rename, so the file is never half written.
bool UcDb::save(File &file) {
    if (file.path.empty() || file.unreadable) {
        file.unsaved = false;
        return true;
    }
    std::string directory = file.path.substr(0, file.path.find_last_of('/'));
    std::string temporary = directory + "/tmp/" + file.path.substr(directory.size() + 1);
    std::error_code ignored;
    fs::create_directories(directory + "/tmp", ignored);
    std::string text = file.document.text();
    int fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    struct stat info;
    bool ok = fd >= 0 && ::write(fd, text.data(), text.size()) == (ssize_t)text.size() && fsync(fd) == 0 &&
              fstat(fd, &info) == 0;
    if (fd >= 0) ::close(fd);
    ok = ok && platform::replace_file(temporary.c_str(), file.path.c_str());
    if (ok) {
        file.stamp = stamp_of(info);
        file.unsaved = false;
    }
    if (!ok) fprintf(stderr, "UC: cannot write %s: %s\n", file.path.c_str(), strerror(errno));
    return ok;
}

namespace {

// The node below root named by path, or null.
UcNode *walk(UcNode &root, const std::vector<std::string> &path) {
    UcNode *node = &root;
    for (const std::string &part : path) {
        node = find_child(*node, part);
        if (!node) return nullptr;
    }
    return node;
}

bool is_leaf(const UcNode &node) { return node_type(node) != UcType::Complex && node.children.empty(); }

} // namespace

bool UcDb::contains(const std::string &name) {
    std::lock_guard lock(lock_);
    ItemName item = split(name);
    if (!item.valid || item.path.empty()) return false;
    File &file = open_file(item);
    UcNode *node = file.present ? walk(file.document.root, item.path) : nullptr;
    return node && is_leaf(*node);
}

std::vector<uint8_t> UcDb::read(const std::string &name, uint32_t size) {
    std::lock_guard lock(lock_);
    std::vector<uint8_t> bytes;
    ItemName item = split(name);
    if (auto found = overrides_.find(name); found != overrides_.end()) {
        bytes = found->second;
    } else if (item.valid) {
        File &file = open_file(item);
        UcNode *node = file.present ? walk(file.document.root, item.path) : nullptr;
        if (node && !item.path.empty() && is_leaf(*node)) bytes = node_bytes(*node);
        else if (const Default *entry = !node && item.persistent && file.defaulted ? default_of(item.dotted) : nullptr)
            bytes = entry->bytes;
    }
    bytes.resize(size);
    return bytes;
}

void UcDb::seed(const std::string &root, const std::vector<Setting> &items, const char *access) {
    std::lock_guard lock(lock_);
    ItemName key = split(root);
    if (!key.valid || !key.path.empty()) return;
    File &file = open_file(key);
    if (file.unreadable) return;
    if (!file.present) create(file, key.root_key, access, false);
    for (const Setting &item : items) {
        File *dirty = nullptr;
        write_locked(root + "." + item.name, item.type, item.bytes.size(), item.bytes.data(), dirty, &file);
    }
    if (file.unsaved) save(file);
}

bool UcDb::write_locked(const std::string &name, UcType type, uint32_t size, const uint8_t *data, File *&dirty_file,
                        File *seed) {
    dirty_file = nullptr;
    ItemName item = split(name);
    if (!item.valid || item.path.empty() || !type_name(type) || type == UcType::None || type == UcType::Complex)
        return false;
    File &file = seed ? *seed : open_file(item);
    if (!file.present) create(file, item.root_key);

    UcNode *node = &file.document.root;
    const std::string *access = node->attribute("access");
    bool created = false;
    for (size_t i = 0; i < item.path.size(); i++) {
        bool last = i + 1 == item.path.size();
        UcNode *child = find_child(*node, item.path[i]);
        if (!child) {
            child = &add_child(*node, (int)i + 1, item.path[i]);
            child->attributes.emplace_back("type", last ? type_name(type) : "complex");
            if (last) {
                uint32_t width = integer_width(type);
                child->attributes.emplace_back("length", std::to_string(width ? width : size));
            }
            if (access && !seed) child->attributes.emplace_back("access", *access);
            created = last;
        } else if (!last ? node_type(*child) != UcType::Complex : !is_leaf(*child)) {
            return false;
        }
        if (const std::string *own = child->attribute("access")) access = own;
        node = child;
    }

    if (seed && !created) return true;
    const std::string *length = node->attribute("length");
    std::vector<uint8_t> bytes =
        fit(node_type(*node), length ? (uint32_t)strtoul(length->c_str(), nullptr, 10) : 0, data, size);
    if (!seed) overrides_.erase(name);
    if (!created && bytes == node_bytes(*node)) {
        if (file.unsaved) dirty_file = &file;
        return true;
    }
    if (created) {
        node->text = render(node_type(*node), bytes, "");
        node->self_closing = node->text.empty();
    } else {
        set_value(*node, bytes);
    }
    dirty_file = &file;
    file.unsaved = true;
    return true;
}

bool UcDb::write(const std::string &name, UcType type, uint32_t size, const uint8_t *data) {
    std::lock_guard lock(lock_);
    File *dirty = nullptr;
    if (!write_locked(name, type, size, data, dirty)) return false;
    return !dirty || save(*dirty);
}

void UcDb::write_batch(const WriteOp *ops, size_t count, bool *results) {
    std::lock_guard lock(lock_);
    std::vector<File *> op_files(count, nullptr);
    std::vector<File *> dirty_files;
    for (size_t i = 0; i < count; i++) {
        File *dirty = nullptr;
        results[i] = write_locked(ops[i].name, ops[i].type, ops[i].size, ops[i].data, dirty);
        if (dirty) {
            op_files[i] = dirty;
            if (std::find(dirty_files.begin(), dirty_files.end(), dirty) == dirty_files.end())
                dirty_files.push_back(dirty);
        }
    }
    for (File *file : dirty_files) {
        if (!save(*file)) {
            for (size_t i = 0; i < count; i++)
                if (op_files[i] == file) results[i] = false;
        }
    }
}

bool UcDb::remove_locked(const std::string &name, File *&dirty_file, File *&removed_file) {
    dirty_file = nullptr;
    removed_file = nullptr;
    ItemName item = split(name);
    if (!item.valid) return false;
    File &file = open_file(item);
    if (item.path.empty() && !file.path.empty() && !file.unreadable && unlink(file.path.c_str()) != 0 &&
        errno != ENOENT) {
        fprintf(stderr, "UC: cannot remove %s: %s\n", file.path.c_str(), strerror(errno));
        return false;
    }
    std::erase_if(overrides_, [&](const auto &entry) {
        return entry.first == name || entry.first.compare(0, name.size() + 1, name + ".") == 0;
    });
    if (item.path.empty()) {
        file.stamp = file.path.empty() ? Stamp{} : stamp_of(file.path);
        file.unsaved = false;
        file.document = UcXml{};
        file.present = false;
        file.defaulted = false;
        removed_file = &file;
        return true;
    }
    UcNode *parent = file.present
                         ? walk(file.document.root, std::vector<std::string>(item.path.begin(), item.path.end() - 1))
                         : nullptr;
    UcNode *node = parent ? find_child(*parent, item.path.back()) : nullptr;
    if (!node) {
        if (file.unsaved) dirty_file = &file;
        return true;
    }
    auto position = std::find_if(parent->children.begin(), parent->children.end(),
                                 [&](const auto &child) { return child.get() == node; });
    std::string closing = node->tail;
    bool was_last = position + 1 == parent->children.end();
    parent->children.erase(position);
    if (parent->children.empty()) parent->text = closing;
    else if (was_last) parent->children.back()->tail = closing;
    dirty_file = &file;
    file.unsaved = true;
    return true;
}

bool UcDb::remove(const std::string &name) {
    std::lock_guard lock(lock_);
    File *dirty = nullptr, *removed = nullptr;
    if (!remove_locked(name, dirty, removed)) return false;
    return !dirty || save(*dirty);
}

void UcDb::remove_batch(const std::string *names, size_t count) {
    std::lock_guard lock(lock_);
    std::vector<File *> dirty_files;
    for (size_t i = 0; i < count; i++) {
        File *dirty = nullptr, *removed = nullptr;
        remove_locked(names[i], dirty, removed);
        if (removed) std::erase(dirty_files, removed);
        if (dirty && std::find(dirty_files.begin(), dirty_files.end(), dirty) == dirty_files.end())
            dirty_files.push_back(dirty);
    }
    for (File *file : dirty_files) save(*file);
}

uint32_t UcDb::get_u32(const std::string &name) {
    std::vector<uint8_t> bytes = read(name, 4);
    return bytes[0] << 24 | bytes[1] << 16 | bytes[2] << 8 | bytes[3];
}

void UcDb::set_u32(const std::string &name, uint32_t value) {
    const uint8_t bytes[4] = {(uint8_t)(value >> 24), (uint8_t)(value >> 16), (uint8_t)(value >> 8), (uint8_t)value};
    write(name, UcType::UnsignedInt, 4, bytes);
}

void UcDb::apply_overrides(const std::string &text) {
    std::lock_guard lock(lock_);
    for (std::string rest = text; !rest.empty();) {
        size_t end = rest.find(';');
        std::string entry = rest.substr(0, end);
        rest = end == std::string::npos ? "" : rest.substr(end + 1);
        size_t equals = entry.find('=');
        if (equals == std::string::npos) continue;
        std::vector<uint8_t> bytes;
        for (const char *value = entry.c_str() + equals + 1; *value;) {
            char *next;
            bytes.push_back((uint8_t)strtoul(value, &next, 0));
            value = *next == ',' ? next + 1 : next + strlen(next);
        }
        overrides_[entry.substr(0, equals)] = bytes;
    }
}

std::string UcDb::file_text(const std::string &root_key) {
    ItemName item = split(root_key);
    if (!item.valid) return {};
    std::lock_guard lock(lock_);
    File &file = open_file(item);
    return file.present ? file.document.text() : std::string();
}
