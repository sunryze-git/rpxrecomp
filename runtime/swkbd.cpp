// Keep the recompiled software keyboard in charge of drawing, touch input and the form's text.
// Export names and AppearArg offsets follow wut's cafe/swkbd.def and nn/swkbd/swkbd_cpp.h.
#include "swkbd.h"
#include "runtime.h"
#include <string_view>

namespace swkbd {
namespace {

// Bound a guest string even when the title specifies no limit.
constexpr uint32_t kMaxUnits = 0x10000;

bool read_text(uint32_t address, std::u16string &text) {
    if (!address) return false;
    for (uint32_t i = 0; i <= kMaxUnits; ++i) {
        if (address > UINT32_MAX - i * 2 || !mapped_memory(address + i * 2, 2)) return false;
        char16_t unit = ld16(address + i * 2);
        if (!unit) return true;
        text.push_back(unit);
    }
    return false;
}

struct Form {
    uint32_t mode = 0, limit = kMaxUnits;
    char16_t left = 0, right = 0;
    std::u16string highlighted;
    bool enabled = true;
    char32_t decision = 0;

    bool accepts(char32_t key) const {
        if (key < 0x20 || (key >= 0x7f && key < 0xa0) || (key >= 0xd800 && key <= 0xdfff) || key > 0x10ffff)
            return false;
        const bool digit = key >= '0' && key <= '9';
        switch (mode) {
        case 0: return true;
        case 1: return digit || key == left || key == right;
        case 2: return key < 0x7f;
        case 3: return digit || (key >= 'a' && key <= 'z') || (key >= 'A' && key <= 'Z') || key == '-' || key == '_';
        default: return false;
        }
    }

    bool edit(std::u16string &text, const std::u32string &keys) {
        if (highlighted != text) highlighted.clear();
        bool changed = false;
        for (char32_t key : keys) {
            if (key == '\r' || key == 0x1b) {
                if (key == '\r' && !enabled) continue;
                decision = key;
                break;
            }
            if (key != '\b' && !accepts(key)) continue;
            const auto kept = highlighted.empty() ? text.size() : 0;
            if (key != '\b' && kept + (key > 0xffff ? 2 : 1) > limit) continue;
            if (!highlighted.empty()) {
                text.clear();
                highlighted.clear();
            }
            if (key == '\b') {
                if (!text.empty()) {
                    const bool pair = text.size() >= 2 && text.back() >= 0xdc00 && text.back() <= 0xdfff &&
                                      text[text.size() - 2] >= 0xd800 && text[text.size() - 2] <= 0xdbff;
                    text.resize(text.size() - (pair ? 2 : 1));
                }
            } else if (key <= 0xffff) {
                text.push_back(char16_t(key));
            } else {
                key -= 0x10000;
                text.push_back(char16_t(0xd800 + (key >> 10)));
                text.push_back(char16_t(0xdc00 + (key & 1023)));
            }
            changed = true;
        }
        return changed;
    }
};

struct Keyboard {
    ppc_func_t *appear, *disappear, *destroy, *calc, *ok, *cancel, *enable, *get, *set, *cursor, *state;
    uint32_t buffer;
    std::mutex lock;
    Form form;
};
ProcessLocal<Keyboard> keyboard;

void appear(PPCContext *c) {
    const uint32_t arg = c->r[3];
    keyboard->appear(c);
    if (!c->r[3] || !mapped_memory(arg, 0xe0)) return;
    std::lock_guard guard(keyboard->lock);
    auto &form = keyboard->form;
    form = {};
    form.mode = ld32(arg + 8);
    form.left = ld16(arg + 0x20);
    form.right = ld16(arg + 0x22);
    form.limit = std::min(ld32(arg + 0xd0), kMaxUnits);
    if (ld32(arg + 0xc0) == 0) form.limit = std::min(form.limit, 40u);
    else if (ld8(arg + 0xdd) && !read_text(ld32(arg + 0xc8), form.highlighted)) form.highlighted.clear();
    current_process().keyboard->open();
}

void disappear(PPCContext *c) {
    keyboard->disappear(c);
    if (c->r[3]) current_process().keyboard->close();
}

void destroy(PPCContext *c) {
    current_process().keyboard->close();
    keyboard->destroy(c);
}

void enable(PPCContext *c) {
    const bool enabled = c->r[3];
    keyboard->enable(c);
    std::lock_guard guard(keyboard->lock);
    keyboard->form.enabled = enabled;
}

template<char32_t key>
void decide(PPCContext *c) {
    const uint32_t out = c->r[3];
    (key == '\r' ? keyboard->ok : keyboard->cancel)(c);
    std::lock_guard guard(keyboard->lock);
    auto &form = keyboard->form;
    if (!current_process().keyboard->id() || form.decision != key) return;
    form.decision = 0;
    if (c->r[3] || (key == '\r' && !form.enabled)) return;
    if (out && mapped_memory(out, 1)) st8(out, 1);
    c->r[3] = 1;
}

// Use the live string on every edit so a GamePad touch or a change by the title is preserved.
bool edit(uint32_t address, uint64_t id, uint32_t &length) {
    std::lock_guard guard(keyboard->lock);
    auto &input = *current_process().keyboard;
    if (input.id() != id) return false;
    auto keys = input.take();
    std::u16string text;
    if (keys.empty() || !read_text(address, text) || !keyboard->form.edit(text, keys)) return false;
    length = uint32_t(text.size());
    for (uint32_t i = 0; i <= length; ++i) st16(keyboard->buffer + i * 2, text[i]);
    return true;
}

void calc(PPCContext *c) {
    keyboard->calc(c);
    auto &input = *current_process().keyboard;
    const uint64_t id = input.id();
    if (!id) return;
    keyboard->state(c);
    if (c->r[3] == 1) return; // keep input through fade-in
    if (c->r[3] != 2) return input.close();
    if (!input.has_keys()) return;
    keyboard->get(c);
    uint32_t length;
    if (!edit(c->r[3], id, length)) return;
    c->r[3] = keyboard->buffer;
    keyboard->set(c);
    c->r[3] = length;
    keyboard->cursor(c);
}

} // namespace

void bind(Process &process) {
    const int module = module_by_name("swkbd");
    if (module < 0) return;
    auto &k = *keyboard;
    struct Export {
        std::string_view name;
        ppc_func_t *&original;
        ppc_func_t *wrapper = nullptr;
        ppc_func_t **slot = nullptr;
    } functions[] = {
        {"SwkbdAppearInputForm__3RplFRCQ3_2nn5swkbd9AppearArg", k.appear, appear},
        {"SwkbdDisappearInputForm__3RplFv", k.disappear, disappear},
        {"SwkbdDestroy__3RplFv", k.destroy, destroy},
        {"SwkbdCalc__3RplFRCQ3_2nn5swkbd14ControllerInfo", k.calc, calc},
        {"SwkbdIsDecideOkButton__3RplFPb", k.ok, decide<'\r'>},
        {"SwkbdIsDecideCancelButton__3RplFPb", k.cancel, decide<0x1b>},
        {"SwkbdSetEnableOkButton__3RplFb", k.enable, enable},
        {"SwkbdGetInputFormString__3RplFv", k.get},
        {"SwkbdSetInputFormString__3RplFPCw", k.set},
        {"SwkbdSetCursorPos__3RplFi", k.cursor},
        {"SwkbdGetStateInputForm__3RplFv", k.state},
    };
    const auto &bundle = *process.bundle;
    for (uint32_t i = 0; i < bundle.export_count; ++i) {
        const auto &e = bundle.exports[i];
        if (e.module != uint32_t(module) || !e.is_func || e.addr - process.code_base >= process.code_size) continue;
        for (auto &fn : functions)
            if (fn.name == e.name) fn.slot = &process.code_table[(e.addr - process.code_base) >> 2];
    }
    // Leave an incomplete or unfamiliar library alone.
    for (auto &fn : functions)
        if (!fn.slot || !*fn.slot) return;
    // Keep the scratch string above the guest's usual allocations, even in titles that never type.
    k.buffer = process.system_arena.alloc((kMaxUnits + 1) * 2, -4);
    if (!k.buffer) return;
    process.keyboard = std::make_shared<Input>();
    for (auto &fn : functions) {
        fn.original = *fn.slot;
        if (fn.wrapper) *fn.slot = fn.wrapper;
    }
}

} // namespace swkbd
