// The console's user configuration (UC): named items grouped by root key, kept in the XML files
// IOSU keeps on the SLC. Independent of the rest of the runtime.
#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

struct stat;

// The item types as the guest numbers them. Calibrated against the items the system titles
// read (types 1, 2, 3, 6, 7, 8); signed integer and float are inferred from the gaps.
enum class UcType : uint32_t {
    None = 0,
    UnsignedByte = 1,
    UnsignedShort = 2,
    UnsignedInt = 3,
    SignedInt = 4,
    Float = 5,
    String = 6,
    HexBinary = 7,
    Complex = 8,
};

// One element of a configuration file. Whitespace is kept as read, so a file that is parsed and
// written again is the same file.
struct UcNode {
    std::string name;
    std::vector<std::pair<std::string, std::string>> attributes;
    // Between the start tag and the first child for a complex node, else the escaped value.
    std::string text;
    bool self_closing = false;
    // An empty value that was written as <x></x>, and goes back to it.
    bool empty_pair = false;
    // After the end tag.
    std::string tail;
    std::vector<std::unique_ptr<UcNode>> children;

    const std::string *attribute(const char *key) const;
};

struct UcXml {
    // Everything before the root element.
    std::string prolog;
    UcNode root;

    // Returns false with the reason for text this dialect does not cover.
    static bool parse(const std::string &text, UcXml &document, std::string &error);
    std::string text() const;
};

// Item values are bytes in the guest's order (big endian).
class UcDb {
public:
    // slc is the host directory of the SLC volume. Empty keeps everything in memory.
    explicit UcDb(std::string slc);

    // The item's bytes padded with zeros to size. An item that is not stored reads as its factory
    // default, or zero. A RECOMP_SYSCONFIG override wins over the stored value.
    std::vector<uint8_t> read(const std::string &name, uint32_t size);
    // Whether a file holds the item; a factory default does not count.
    bool contains(const std::string &name);
    struct Setting {
        std::string name;
        UcType type;
        std::vector<uint8_t> bytes;
    };
    // Supply missing items below one root at startup, leaving saved values and run-only overrides alone.
    void seed(const std::string &root, const std::vector<Setting> &items, const char *access = nullptr);
    struct WriteOp {
        std::string name;
        UcType type;
        uint32_t size;
        const uint8_t *data;
    };

    // Creates the item if needed (type and size as the guest gave them); stores the value and
    // writes the root key's file. An existing item keeps its declared type and length.
    bool write(const std::string &name, UcType type, uint32_t size, const uint8_t *data);
    // Applies multiple writes under one lock and saves each modified file once.
    void write_batch(const WriteOp *ops, size_t count, bool *results);
    // An item, or a whole subtree. Deleting a root key removes its file.
    bool remove(const std::string &name);
    // Applies multiple removals under one lock and saves each modified file once.
    void remove_batch(const std::string *names, size_t count);

    // Helpers for host code holding a 4 byte unsigned item.
    uint32_t get_u32(const std::string &name);
    void set_u32(const std::string &name, uint32_t value);

    // Replaces what read returns without touching the stored value: applied after load, never saved.
    // Text as in RECOMP_SYSCONFIG: name=b0,b1,...[;name=...].
    void apply_overrides(const std::string &text);

    // The text of a root key's file as it would be saved; for tests. Empty if there is no such file.
    std::string file_text(const std::string &root_key);

private:
    struct ItemName;
    // A file's identity on disk; size -1 for no file.
    struct Stamp {
        uint64_t inode = 0;
        int64_t size = -1, modified = 0;
        bool operator==(const Stamp &) const = default;
    };
    struct File {
        std::string path; // empty: memory only
        UcXml document;
        bool loaded = false;
        bool present = false;  // the document holds a root element
        bool defaulted = true; // items the file lacks read as their factory default
        // The file as last read or written here. IOSU's own UC writes the same files.
        Stamp stamp;
        bool unreadable = false; // reported and left alone until it changes
        bool unsaved = false;    // changed here since the last save
    };

    static ItemName split(const std::string &name);
    static Stamp stamp_of(const std::string &path);
    static Stamp stamp_of(const struct stat &info);
    File &open_file(const ItemName &item);
    void load(File &file, const std::string &root_key);
    void create(File &file, const std::string &root_key, const char *access = "777", bool factory = true);
    bool save(File &file);
    bool write_locked(const std::string &name, UcType type, uint32_t size, const uint8_t *data, File *&dirty_file,
                      File *seed = nullptr);
    bool remove_locked(const std::string &name, File *&dirty_file, File *&removed_file);

    std::string slc_;
    std::mutex lock_;
    std::map<std::string, File> files_;
    std::map<std::string, std::vector<uint8_t>> overrides_;
};

// The runtime's database: the SLC of the NAND, or memory only without one. RECOMP_SYSCONFIG
// replaces items for the run.
UcDb &ucdb();
