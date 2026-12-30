// Host tests for the user configuration database (runtime/ucdb.cpp). Everything happens in
// temporary directories. UCDB_REAL_FILES names a directory with the console's own config/ and
// proc/prefs/ files; the round trip over them is skipped without it. Values are never printed.
#include "check.h"
#include "files.h"
#include "ucdb.h"
#include <cstdlib>
#include <cstring>
#include <filesystem>

namespace fs = std::filesystem;

static uint32_t be(const std::vector<uint8_t> &bytes) {
    uint32_t value = 0;
    for (uint8_t byte : bytes) value = value << 8 | byte;
    return value;
}

static std::vector<uint8_t> bytes_of(uint32_t value, int width) {
    std::vector<uint8_t> bytes;
    for (int i = width - 1; i >= 0; i--) bytes.push_back(value >> (8 * i));
    return bytes;
}

static UcType type_of(const UcNode &node) {
    const std::string *name = node.attribute("type");
    static const char *const names[] = {"",      "unsignedByte", "unsignedShort", "unsignedInt", "signedInt",
                                        "float", "string",       "hexBinary",     "complex"};
    for (uint32_t type = 1; name && type <= 8; type++)
        if (*name == names[type]) return (UcType)type;
    return UcType::None;
}

static const char *const kSample = "<?xml version=\"1.0\" encoding=\"utf-8\"?> \n"
                                   "<demo type=\"complex\" access=\"777\"> \n"
                                   "  <count type=\"unsignedInt\" length=\"4\" access=\"777\">7</count> \n"
                                   "  <name type=\"string\" length=\"8\" access=\"777\">abc</name> \n"
                                   "  <blank type=\"string\" length=\"8\" access=\"777\" /> \n"
                                   "  <key type=\"hexBinary\" length=\"3\" access=\"777\">0A0b0C</key> \n"
                                   "  <inner type=\"complex\"> \n"
                                   "    <flag type=\"unsignedByte\" length=\"1\">1</flag> \n"
                                   "  </inner> \n"
                                   "</demo>\n";

struct Leaf {
    std::string name;
    UcType type;
    uint32_t size;
};

// The items of a document in file order.
static void leaves(const UcNode &node, const std::string &prefix, std::vector<Leaf> &out) {
    for (const auto &child : node.children) {
        std::string name = prefix + "." + child->name;
        if (type_of(*child) == UcType::Complex) {
            leaves(*child, name, out);
        } else {
            const std::string *length = child->attribute("length");
            out.push_back({name, type_of(*child), length ? (uint32_t)strtoul(length->c_str(), nullptr, 10) : 0});
        }
    }
}

static void test_xml(const fs::path &) {
    UcXml document;
    std::string error;
    CHECK(UcXml::parse(kSample, document, error));
    CHECK(document.text() == kSample);
    CHECK(document.root.name == "demo");
    CHECK(document.root.children.size() == 5);
    CHECK(document.root.children[2]->self_closing);

    // Text this dialect does not cover is refused, not rewritten.
    for (const char *bad : {"", "<a>", "<a></b>", "<a type='x'></a>", "<a><!-- c --></a>", "<a>text<b></b></a>", "<a/>",
                            "<a></a>x", "<a  b=\"1\"></a>"}) {
        UcXml other;
        CHECK(!UcXml::parse(bad, other, error));
    }
    CHECK(UcXml::parse("<a></a>", document, error));

    // The guest writes these files, and the parser follows their nesting on the host's stack.
    auto nested = [](size_t levels) {
        std::string text;
        for (size_t i = 0; i < levels; i++) text += "<a>";
        for (size_t i = 0; i < levels; i++) text += "</a>";
        return text;
    };
    UcXml deep;
    CHECK(UcXml::parse(nested(64), deep, error));
    CHECK(!UcXml::parse(nested(65), deep, error));
    CHECK(!UcXml::parse(nested(1000000), deep, error));
    CHECK(document.text() == "<a></a>");
}

static void test_read_write(const fs::path &base) {
    fs::path slc = base / "rw";
    spit(slc / "proc/prefs/demo.xml", kSample);
    UcDb db(slc.string());

    CHECK(be(db.read("demo.count", 4)) == 7);
    CHECK(be(db.read("slc:demo.count", 4)) == 7);
    CHECK(db.read("demo.name", 8) == (std::vector<uint8_t>{'a', 'b', 'c', 0, 0, 0, 0, 0}));
    CHECK(db.read("demo.blank", 8) == std::vector<uint8_t>(8, 0));
    CHECK(db.read("demo.key", 3) == (std::vector<uint8_t>{0x0A, 0x0B, 0x0C}));
    CHECK(db.read("demo.inner.flag", 1) == std::vector<uint8_t>{1});
    // Not stored: zero, whatever the size.
    CHECK(db.read("demo.missing", 3) == std::vector<uint8_t>(3, 0));
    CHECK(db.read("nofile.item", 4) == std::vector<uint8_t>(4, 0));
    CHECK(db.read("demo", 0).empty());
    CHECK(db.read("bad name", 2) == std::vector<uint8_t>(2, 0));
    CHECK(db.read("../x.y", 2) == std::vector<uint8_t>(2, 0));

    // An edit keeps the item's declared length and the file's look; the console drops the
    // trailing space of an item it rewrites.
    CHECK(db.write("demo.count", UcType::UnsignedInt, 4, bytes_of(300, 4).data()));
    CHECK(be(db.read("demo.count", 4)) == 300);
    std::string text = slurp(slc / "proc/prefs/demo.xml");
    CHECK(text.find("<count type=\"unsignedInt\" length=\"4\" access=\"777\">300</count>\n\n  <name") !=
          std::string::npos);
    CHECK(text.find("<name type=\"string\" length=\"8\" access=\"777\">abc</name> \n") != std::string::npos);
    CHECK(!fs::exists(slc / "proc/prefs/tmp/demo.xml"));

    // Strings stop at the first zero and fit the declared length; empty ones are self-closing.
    const uint8_t longer[] = {'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j'};
    CHECK(db.write("demo.name", UcType::String, 10, longer));
    CHECK(db.read("demo.name", 8) == (std::vector<uint8_t>{'a', 'b', 'c', 'd', 'e', 'f', 'g', 0}));
    const uint8_t zero[] = {0, 'x'};
    CHECK(db.write("demo.name", UcType::String, 2, zero));
    CHECK(slurp(slc / "proc/prefs/demo.xml").find("<name type=\"string\" length=\"8\" access=\"777\" />") !=
          std::string::npos);
    CHECK(db.write("demo.blank", UcType::String, 3, (const uint8_t *)"hi"));
    CHECK(slurp(slc / "proc/prefs/demo.xml").find(">hi</blank>") != std::string::npos);

    // Hexadecimal digits keep the case the item had.
    const uint8_t key[] = {0xAB, 0xCD, 0xEF};
    CHECK(db.write("demo.key", UcType::HexBinary, 3, key));
    CHECK(slurp(slc / "proc/prefs/demo.xml").find(">ABCDEF</key>") != std::string::npos);

    // An item that is a node of another kind cannot be written as a leaf.
    CHECK(!db.write("demo.inner", UcType::UnsignedByte, 1, key));
    CHECK(!db.write("demo.count.deeper", UcType::UnsignedByte, 1, key));
    CHECK(!db.write("demo", UcType::UnsignedByte, 1, key));
    CHECK(!db.write("bad name.x", UcType::UnsignedByte, 1, key));
    CHECK(!db.write("demo.x", UcType::Complex, 0, key));

    // A type the console does not define is refused without touching the file.
    const std::string before_types = slurp(slc / "proc/prefs/demo.xml");
    const std::vector<uint8_t> one = bytes_of(1, 4);
    for (uint32_t bad_type : {9u, 0xFFFFFFFFu}) {
        CHECK(!db.write("demo.newitem", (UcType)bad_type, 4, one.data()));
        UcDb::WriteOp op{"demo.newitem", (UcType)bad_type, 4, one.data()};
        bool result = true;
        db.write_batch(&op, 1, &result);
        CHECK(!result);
    }
    CHECK(slurp(slc / "proc/prefs/demo.xml") == before_types);

    // New items, also below a new complex node, follow the file's indentation and attributes.
    CHECK(db.write("demo.added", UcType::UnsignedShort, 2, bytes_of(0x1234, 2).data()));
    CHECK(db.write("demo.group.sub.value", UcType::UnsignedByte, 1, bytes_of(9, 1).data()));
    text = slurp(slc / "proc/prefs/demo.xml");
    CHECK(
        text.find(
            "</inner> \n  <added type=\"unsignedShort\" length=\"2\" access=\"777\">4660</added> \n  <group type=\"complex\" access=\"777\"> \n"
            "    <sub type=\"complex\" access=\"777\"> \n      <value type=\"unsignedByte\" length=\"1\" access=\"777\">9</value> \n"
            "    </sub> \n  </group> \n</demo>\n") != std::string::npos);

    // A second database over the same files sees the changes.
    UcDb again(slc.string());
    CHECK(be(again.read("demo.count", 4)) == 300);
    CHECK(be(again.read("demo.group.sub.value", 1)) == 9);
    CHECK(again.file_text("demo") == text);

    // Delete an item, a subtree, then the file.
    CHECK(db.remove("demo.group"));
    CHECK(db.remove("demo.added"));
    CHECK(db.read("demo.group.sub.value", 1) == std::vector<uint8_t>{0});
    CHECK(slurp(slc / "proc/prefs/demo.xml").find("added") == std::string::npos);
    CHECK(slurp(slc / "proc/prefs/demo.xml").find("</inner> \n</demo>\n") != std::string::npos);
    CHECK(db.remove("demo"));
    CHECK(!fs::exists(slc / "proc/prefs/demo.xml"));
    CHECK(db.read("demo.count", 4) == std::vector<uint8_t>(4, 0));
}

static void test_failed_save_retries(const fs::path &base) {
    const uint8_t value[] = {7};
    const std::string name = "demo.value";
    for (bool batch : {false, true}) {
        const auto slc = base / (batch ? "retry-batch" : "retry");
        const auto file = slc / "proc/prefs/demo.xml", temporary = slc / "proc/prefs/tmp/demo.xml";
        UcDb db(slc.string());
        auto write = [&] {
            if (!batch) return db.write(name, UcType::UnsignedByte, 1, value);
            UcDb::WriteOp op{name, UcType::UnsignedByte, 1, value};
            bool result = false;
            db.write_batch(&op, 1, &result);
            return result;
        };

        // A directory in place of the temporary file blocks saves even when running as root.
        fs::create_directories(temporary);
        CHECK(!write());
        CHECK(be(db.read(name, 1)) == 7);
        CHECK(!write() && !fs::exists(file));
        fs::remove(temporary);
        CHECK(write() && slurp(file).find(">7</value>") != std::string::npos);

        fs::create_directory(temporary);
        CHECK(!db.remove(name));
        if (batch) db.remove_batch(&name, 1);
        else CHECK(!db.remove(name));
        CHECK(slurp(file).find(">7</value>") != std::string::npos);
        fs::remove(temporary);
        if (batch) db.remove_batch(&name, 1);
        else CHECK(db.remove(name));
        CHECK(fs::is_regular_file(file) && slurp(file).find("<value") == std::string::npos);
    }

    // An unsuccessful unlink must leave the pending value available for retry.
    const auto slc = base / "retry-root", file = slc / "proc/prefs/demo.xml";
    UcDb db(slc.string());
    fs::create_directories(slc / "proc/prefs/tmp/demo.xml");
    CHECK(!db.write(name, UcType::UnsignedByte, 1, value));
    fs::create_directory(file);
    CHECK(!db.remove("demo"));
    CHECK(be(db.read(name, 1)) == 7);
    fs::remove(file);
    CHECK(db.remove("demo"));
    CHECK(!db.contains(name));
}

static void test_volumes(const fs::path &base) {
    fs::path slc = base / "volumes";
    UcDb db(slc.string());
    // ram: items live in memory and have their own namespace.
    CHECK(db.write("ram:rootflg.cos_relaunch", UcType::UnsignedByte, 1, bytes_of(1, 1).data()));
    CHECK(db.read("ram:rootflg.cos_relaunch", 1) == std::vector<uint8_t>{1});
    CHECK(db.read("rootflg.cos_relaunch", 1) == std::vector<uint8_t>{0});
    CHECK(!fs::exists(slc));
    // So is another volume, and a bare root key is complex.
    CHECK(db.write("mlc:thing.value", UcType::UnsignedByte, 1, bytes_of(3, 1).data()));
    CHECK(db.read("mlc:thing.value", 1) == std::vector<uint8_t>{3});
    CHECK(!fs::exists(slc));
    // slc: is the same as no prefix; system, sys_prod, rtc and eco are in config.
    CHECK(db.write("slc:sys_prod.version", UcType::UnsignedInt, 4, bytes_of(5, 4).data()));
    CHECK(db.write("eco.enable", UcType::UnsignedInt, 4, bytes_of(1, 4).data()));
    CHECK(db.write("slc:cafe.language", UcType::UnsignedInt, 4, bytes_of(2, 4).data()));
    CHECK(be(db.read("sys_prod.version", 4)) == 5);
    CHECK(fs::exists(slc / "config/sys_prod.xml"));
    CHECK(fs::exists(slc / "config/eco.xml"));
    CHECK(fs::exists(slc / "proc/prefs/cafe.xml"));
    CHECK(!fs::exists(slc / "config/cafe.xml"));

    // No SLC directory: nothing is stored.
    UcDb memory("");
    CHECK(memory.write("cafe.language", UcType::UnsignedInt, 4, bytes_of(9, 4).data()));
    CHECK(be(memory.read("cafe.language", 4)) == 9);
}

static void test_defaults_and_overrides(const fs::path &base) {
    fs::path slc = base / "defaults";
    UcDb db(slc.string());
    // The console as the system titles expect it, until a file says otherwise.
    CHECK(db.read("cafe.initial_launch", 1) == std::vector<uint8_t>{2});
    CHECK(db.read("cafe.eula_agree", 1) == std::vector<uint8_t>{1});
    CHECK(be(db.read("cafe.language", 4)) == 1);
    CHECK(be(db.read("cafe.cntry_reg", 4)) == 49);
    CHECK(be(db.read("caffeine.version", 2)) == 1);
    CHECK(be(db.read("im_cfg.apd_seconds", 4)) == 3600);
    CHECK(be(db.read("im_cfg.dim_seconds", 4)) == 300);
    CHECK(!fs::exists(slc));

    // The first write creates the file with every default and the new value, in the console's look.
    db.set_u32("cafe.language", 5);
    std::string text = slurp(slc / "proc/prefs/cafe.xml");
    CHECK(
        text.rfind(
            "<?xml version=\"1.0\" encoding=\"utf-8\"?> \n<cafe type=\"complex\" access=\"777\"> \n  <initial_launch type=\"unsignedByte\"",
            0) == 0);
    CHECK(text.find("<language type=\"unsignedInt\" length=\"4\" access=\"777\">5</language>\n\n  <cntry_reg") !=
          std::string::npos);
    CHECK(text.find(">49</cntry_reg> \n") != std::string::npos);
    CHECK(text.size() > 2 && text.compare(text.size() - 10, 10, " \n</cafe>\n") == 0);
    CHECK(db.get_u32("cafe.language") == 5);

    // An existing file without an item still falls back to the default; a deleted root key does not.
    CHECK(db.remove("cafe.language"));
    CHECK(db.get_u32("cafe.language") == 1);
    CHECK(db.remove("cafe"));
    CHECK(db.read("cafe.initial_launch", 1) == std::vector<uint8_t>{0});

    // An override changes what is read and is never written; a write by the program ends it.
    UcDb other(slc.string());
    other.apply_overrides("cafe.language=0,0,0,9;caffeine.version=0x01,2;junk;im_cfg.dim_seconds=1");
    CHECK(be(other.read("cafe.language", 4)) == 9);
    CHECK(other.read("caffeine.version", 2) == (std::vector<uint8_t>{1, 2}));
    CHECK(be(other.read("im_cfg.dim_seconds", 4)) == 0x01000000);
    other.set_u32("cafe.cntry_reg", 77);
    CHECK(slurp(slc / "proc/prefs/cafe.xml").find(">9<") == std::string::npos);
    CHECK(be(other.read("cafe.language", 4)) == 9);
    other.set_u32("cafe.language", 3);
    CHECK(be(other.read("cafe.language", 4)) == 3);

    // Writing the value the file already holds ends an override too, and so does deleting the item.
    other.apply_overrides("cafe.language=0,0,0,9");
    CHECK(be(other.read("cafe.language", 4)) == 9);
    other.set_u32("cafe.language", 3);
    CHECK(be(other.read("cafe.language", 4)) == 3);
    other.apply_overrides("cafe.language=0,0,0,9");
    CHECK(other.remove("cafe.language"));
    CHECK(be(other.read("cafe.language", 4)) == 1);

    // Deleting a node ends the overrides below it, and only those.
    other.apply_overrides("cafe.language=0,0,0,9;caffeine.version=0,2");
    CHECK(other.remove("cafe.lang"));
    CHECK(be(other.read("cafe.language", 4)) == 9);
    CHECK(other.remove("cafe"));
    CHECK(be(other.read("cafe.language", 4)) == 0);
    CHECK(other.read("caffeine.version", 2) == (std::vector<uint8_t>{0, 2}));
}

static void test_bad_files(const fs::path &base) {
    fs::path slc = base / "bad";
    spit(slc / "proc/prefs/cafe.xml", "<cafe type='complex'></cafe>");
    spit(slc / "proc/prefs/wrong.xml", "<cafe type=\"complex\"></cafe>\n");
    UcDb db(slc.string());
    // A file that cannot be parsed stays as it is; the database works in memory for that root key.
    CHECK(db.read("cafe.language", 4) == (std::vector<uint8_t>{0, 0, 0, 1}));
    db.set_u32("cafe.language", 8);
    CHECK(db.get_u32("cafe.language") == 8);
    CHECK(slurp(slc / "proc/prefs/cafe.xml") == "<cafe type='complex'></cafe>");
    db.set_u32("wrong.x", 1);
    CHECK(slurp(slc / "proc/prefs/wrong.xml") == "<cafe type=\"complex\"></cafe>\n");
}

// IOSU's own UC replaces and deletes the same files; a write here keeps what it changed.
static void test_other_writer(const fs::path &base) {
    fs::path slc = base / "other";
    fs::path file = slc / "proc/prefs/demo.xml";
    spit(file, kSample);
    UcDb db(slc.string());
    CHECK(be(db.read("demo.count", 4)) == 7);

    std::string replaced = kSample;
    replaced.replace(replaced.find(">7<"), 3, ">8<");
    replaced.replace(replaced.find("</demo>"), 7, "  <theirs type=\"unsignedByte\" length=\"1\">1</theirs>\n</demo>");
    spit(slc / "proc/prefs/tmp/demo.xml", replaced);
    fs::rename(slc / "proc/prefs/tmp/demo.xml", file);
    CHECK(be(db.read("demo.count", 4)) == 8);
    CHECK(db.write("demo.added", UcType::UnsignedByte, 1, bytes_of(2, 1).data()));
    std::string text = slurp(file);
    CHECK(text.find(">8</count>") != std::string::npos);
    CHECK(text.find("<theirs") != std::string::npos);
    CHECK(text.find("<added") != std::string::npos);

    // A deleted file stays deleted until the next write, which starts a new one.
    fs::remove(file);
    CHECK(db.read("demo.count", 4) == std::vector<uint8_t>(4, 0));
    CHECK(db.write("demo.fresh", UcType::UnsignedByte, 1, bytes_of(1, 1).data()));
    text = slurp(file);
    CHECK(text.find("<fresh") != std::string::npos);
    CHECK(text.find("<count") == std::string::npos);

    // A file caught half written is left alone, and read again once it is whole.
    spit(file, "<?xml version=\"1.0\" encoding=\"utf-8\"?> \n<demo type=\"complex\"");
    CHECK(db.read("demo.fresh", 1) == std::vector<uint8_t>{0});
    CHECK(db.write("demo.fresh", UcType::UnsignedByte, 1, bytes_of(5, 1).data()));
    CHECK(slurp(file).find("<fresh") == std::string::npos);
    spit(file, kSample);
    CHECK(be(db.read("demo.count", 4)) == 7);
    CHECK(db.write("demo.count", UcType::UnsignedInt, 4, bytes_of(11, 4).data()));
    CHECK(slurp(file).find(">11</count>") != std::string::npos);
}

static bool is_xml(const fs::path &path) { return path.extension() == ".xml"; }

// Every file of the console, byte for byte, then item by item through the database.
static void test_real_files(const fs::path &base, const fs::path &real) {
    fs::path slc = base / "real";
    size_t files = 0, items = 0;
    for (const char *directory : {"config", "proc/prefs"}) {
        if (!fs::is_directory(real / directory)) continue;
        for (const auto &entry : fs::directory_iterator(real / directory)) {
            if (!is_xml(entry.path())) continue;
            fs::create_directories(slc / directory);
            fs::copy_file(entry.path(), slc / directory / entry.path().filename());
        }
    }
    for (const char *directory : {"config", "proc/prefs"}) {
        if (!fs::is_directory(slc / directory)) continue;
        for (const auto &entry : fs::directory_iterator(slc / directory)) {
            if (!is_xml(entry.path())) continue;
            std::string original = slurp(entry.path()), key = entry.path().stem().string(), error;
            files++;

            // The tree writes its text back unchanged.
            UcXml document;
            if (!UcXml::parse(original, document, error)) {
                fprintf(stderr, "%s: not parsed: %s\n", entry.path().filename().c_str(), error.c_str());
                g_failures++;
                continue;
            }
            CHECK(document.text() == original);

            // The database serves the file as it is.
            UcDb db(slc.string());
            CHECK(db.file_text(key) == original);
            std::vector<Leaf> list;
            leaves(document.root, key, list);
            items += list.size();

            // Writing every item with the value it has changes nothing.
            for (const Leaf &leaf : list) {
                std::vector<uint8_t> value = db.read(leaf.name, leaf.size);
                if (!db.write(leaf.name, leaf.type, leaf.size, value.data())) {
                    fprintf(stderr, "%s: %s: write refused\n", entry.path().filename().c_str(), leaf.name.c_str());
                    g_failures++;
                }
            }
            CHECK(slurp(entry.path()) == original);

            // Changing an item and changing it back gives the item's own text again: the way the
            // database renders a value is the way the console wrote it. Only the trailing space
            // the console drops from an item it rewrites differs.
            for (const Leaf &leaf : list) {
                std::vector<uint8_t> value = db.read(leaf.name, leaf.size), other = value;
                // A string changes at its start, since its end is padding; so does a float, which
                // keeps few digits.
                size_t at = leaf.type == UcType::String || leaf.type == UcType::Float ? 0 : other.size() - 1;
                if (other.empty()) other.push_back('x');
                else other[at] = other[at] ^ 1 ? other[at] ^ 1 : 'x';
                db.write(leaf.name, leaf.type, leaf.size, other.data());
                if (db.read(leaf.name, leaf.size) == value) {
                    fprintf(stderr, "%s: %s: not changed\n", entry.path().filename().c_str(), leaf.name.c_str());
                    g_failures++;
                }
                db.write(leaf.name, leaf.type, leaf.size, value.data());
            }
            std::string restored = slurp(entry.path());
            UcXml after;
            CHECK(UcXml::parse(restored, after, error));
            std::vector<Leaf> after_list;
            leaves(after.root, key, after_list);
            CHECK(after_list.size() == list.size());
            struct Pair {
                const UcNode *left, *right;
            };
            std::vector<Pair> stack = {{&document.root, &after.root}};
            while (!stack.empty()) {
                Pair pair = stack.back();
                stack.pop_back();
                CHECK(pair.left->name == pair.right->name);
                CHECK(pair.left->attributes == pair.right->attributes);
                CHECK(pair.left->self_closing == pair.right->self_closing);
                CHECK(pair.left->children.size() == pair.right->children.size());
                if (pair.left->children.empty()) CHECK(pair.left->text == pair.right->text);
                for (size_t i = 0; i < pair.left->children.size() && i < pair.right->children.size(); i++) {
                    stack.push_back({pair.left->children[i].get(), pair.right->children[i].get()});
                    // The edit dropped one space of the tail at most.
                    const std::string &was = pair.left->children[i]->tail, &now = pair.right->children[i]->tail;
                    CHECK(was == now || (!was.empty() && was[0] == ' ' && now == "\n" + was.substr(1)));
                }
            }
        }
    }
    printf("ucdb_test: %zu real files and %zu items round-trip\n", files, items);
    CHECK(files > 0);
}

int main() {
    const char *temp = getenv("TMPDIR");
    std::string pattern = std::string(temp ? temp : "/tmp") + "/ucdb-test-XXXXXX";
    if (!mkdtemp(pattern.data())) {
        perror("mkdtemp");
        return 2;
    }
    fs::path base = pattern;
    test_xml(base);
    test_read_write(base);
    test_failed_save_retries(base);
    test_volumes(base);
    test_defaults_and_overrides(base);
    test_bad_files(base);
    test_other_writer(base);
    if (const char *real = getenv("UCDB_REAL_FILES"); real && fs::is_directory(real)) test_real_files(base, real);
    else puts("ucdb_test: no directory at UCDB_REAL_FILES, real files skipped");
    fs::remove_all(base);
    if (g_failures) {
        fprintf(stderr, "%d checks failed\n", g_failures);
        return 1;
    }
    puts("ucdb_test: all checks passed");
    return 0;
}
