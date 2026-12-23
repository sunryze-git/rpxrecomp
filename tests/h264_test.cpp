// Exercise h264.rpl through the registered guest exports.
#include "runtime.h"
#include <cassert>
#include <map>
#include <string>
#include <vector>

__thread uint8_t *ppc_mem;
__thread Process *tls_process;
thread_local const char *tls_host_function;
static bool locked;
void sched_enter() {
    assert(!locked);
    locked = true;
}
void sched_leave() {
    assert(locked);
    locked = false;
}
void ppc_no_process(const char *) {
    abort();
}
void log_line(const char *, ...) {
}
static uint32_t scratch = 0x5000;
static unsigned allocations;
uint32_t Arena::alloc(uint32_t bytes, int32_t) {
    uint32_t addr = scratch;
    scratch += (bytes + 15) & ~15u;
    assert(scratch < 0x7000);
    allocations++;
    return addr;
}
bool Arena::free(uint32_t) {
    assert(allocations);
    if (!--allocations) scratch = 0x5000;
    return true;
}

static auto &exports() {
    static std::map<std::string, ppc_func_t *> functions;
    return functions;
}
HleFunction::HleFunction(const char *name, ppc_func_t *fn) {
    exports().emplace(name, fn);
}

static auto &local_types() {
    static std::vector<std::pair<void *(*)(), void (*)(void *)>> types;
    return types;
}
size_t process_local_register(void *(*create)(), void (*destroy)(void *)) {
    local_types().emplace_back(create, destroy);
    return local_types().size() - 1;
}
Process::Process(bool) {
    for (size_t i = 0; i < local_types().size(); i++) locals[i] = local_types()[i].first();
}
Process::~Process() {
    for (size_t i = 0; i < local_types().size(); i++) local_types()[i].second(locals[i]);
}

// One solid red 32x16 baseline frame encoded by libx264, with the SEI removed.
constexpr uint8_t red[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xc0, 0x0a, 0xd9, 0x0b, 0xb0, 0x11, 0x00, 0x00, 0x03,
    0x00, 0x01, 0x00, 0x00, 0x03, 0x00, 0x32, 0x0f, 0x12, 0x26, 0x48, 0x00, 0x00, 0x00, 0x01,
    0x68, 0xcb, 0x83, 0xcb, 0x20, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x0a, 0xf1, 0x18, 0xa0,
    0x00, 0x24, 0x03, 0x1c, 0x00, 0x04, 0x3a, 0xe3, 0x80, 0x00, 0x97, 0xc4, 0x9e,
};
// libx264 with AUDs and one B-frame. Decode order is I, P, B and display order is I, B, P.
constexpr uint8_t reordered[] = {
    0x00, 0x00, 0x00, 0x01, 0x09, 0x10, 0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x0a, 0xac, 0xe4, 0x2e,
    0xc0, 0x44, 0x00, 0x00, 0x03, 0x00, 0x04, 0x00, 0x00, 0x03, 0x00, 0xc8, 0x3c, 0x48, 0x94, 0x48, 0x00,
    0x00, 0x00, 0x01, 0x68, 0xeb, 0xe3, 0xcb, 0x22, 0xc0, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x00, 0xcf,
    0xfe, 0xdf, 0x32, 0xf8, 0x14, 0xcd, 0xc5, 0x89, 0xce, 0xcc, 0x80, 0x5c, 0x9e, 0x94, 0xc2, 0x5f, 0x00,
    0x00, 0x00, 0x01, 0x09, 0x30, 0x00, 0x00, 0x01, 0x41, 0x9a, 0x29, 0xb1, 0x0a, 0xff, 0xfe, 0x70, 0x00,
    0x00, 0x00, 0x01, 0x09, 0x50, 0x00, 0x00, 0x01, 0x01, 0x9e, 0x45, 0xe4, 0x2b, 0xff, 0x93, 0x81,
};
// SEI units: a recovery point at the next picture, and an empty user data message.
constexpr uint8_t recovery[] = {0x00, 0x00, 0x01, 0x06, 0x06, 0x01, 0x84, 0x80};
// The same with recovery_frame_cnt 4, and with a payload size of zero.
constexpr uint8_t later_recovery[] = {0x00, 0x00, 0x01, 0x06, 0x06, 0x02, 0x2c, 0x40, 0x80};
constexpr uint8_t empty_recovery[] = {0x00, 0x00, 0x01, 0x06, 0x06, 0x00, 0x80};
constexpr uint8_t user_data[] = {0x00, 0x00, 0x01, 0x06, 0x05, 0x00, 0x80};
// Hand-written gray 16x32 pictures, each as a top and a bottom field of one macroblock. The parameter sets come first.
constexpr uint8_t fields[] = {
    0x00, 0x00, 0x01, 0x67, 0x4d, 0x00, 0x0a, 0xf4, 0xc9, 0x00, 0x00, 0x01, 0x68, 0xce, 0x38, 0x80,
    0x00, 0x00, 0x01, 0x65, 0x88, 0x85, 0x02, 0x4f, 0x00, 0x00, 0x01, 0x41, 0x88, 0x86, 0x29, 0x3c,
    0x00, 0x00, 0x01, 0x41, 0x88, 0x8c, 0x49, 0x3c, 0x00, 0x00, 0x01, 0x41, 0x88, 0x8e, 0x69, 0x3c,
};
constexpr uint32_t stream = 0x1000, image = 0x2000, work = 0x10000, callback = 0x1234;
constexpr uint32_t buffers[] = {image, 0x9000, 0x7000};
static int frames;
static bool buffered, record_images;
static std::vector<uint32_t> images;

uint32_t guest_call(PPCContext *, uint32_t addr, uint32_t info, uint32_t, uint32_t, uint32_t) {
    assert(!locked);
    assert(addr == callback && ld32(info) == 1 && ld32(info + 8) == 0x5678);
    uint32_t frame = ld32(ld32(info + 4));
    if (record_images) {
        assert(ld32(frame + 0x10) * ld32(frame + 0x14) == 32 * 16);
        images.push_back(ld32(frame + 0x44));
        frames++;
        return 0;
    }
    assert(!buffered || frames < 3);
    uint32_t output = buffered ? buffers[frames] : image;
    assert(ld32(frame) == 100 && ldf64(frame + 8) == (buffered ? frames + 1.25 : 1.25));
    assert(ld32(frame + 0x10) == 32 && ld32(frame + 0x14) == 16);
    assert(ld32(frame + 0x18) == 256 && ld32(frame + 0x44) == output);
    for (int y = 0; y < 24; y++)
        for (int x = 0; x < 32; x++) assert(ppc_mem[output + y * 256 + x] == (y < 16 ? 81 : x % 2 ? 240 : 90));
    frames++;
    return 0;
}

static uint32_t call(const char *name, std::initializer_list<uint32_t> args, double timestamp = 1.25) {
    PPCContext c{};
    c.r[1] = 0xf000;
    c.f[1] = timestamp;
    int reg = 3;
    for (uint32_t arg : args) c.r[reg++] = arg;
    exports().at(name)(&c);
    assert(c.r[1] == 0xf000);
    return c.r[3];
}

int main() {
    std::vector<uint8_t> memory(32 << 20);
    ppc_mem = memory.data();
    Process process;
    tls_process = &process;
    memcpy(ppc_mem + stream, red, sizeof(red));
    assert(call("H264DECGetImageSize", {stream, 7, 0, 0x100, 0x104}) != 0);
    assert(call("H264DECGetImageSize", {stream, sizeof(red), 0, 0x100, 0x104}) == 0);
    assert(ld32(0x100) == 32 && ld32(0x104) == 16);
    assert(call("H264DECMemoryRequirement", {66, 31, 1280, 720, 0x108}) == 0);
    assert(ld32(0x108) && ld32(0x108) <= memory.size() - work);
    assert(call("H264DECInitParam", {ld32(0x108), work}) == 0);
    assert(call("H264DECSetParam_FPTR_OUTPUT", {work, callback}) == 0);
    st32(0x110, 0x5678);
    assert(call("H264DECSetParam_USER_MEMORY", {work, 0x110}) == 0);
    assert(call("H264DECSetParam_OUTPUT_PER_FRAME", {work, 1}) == 0);
    assert(call("H264DECOpen", {work}) == 0);
    assert(call("H264DECExecute", {work, image}) != 0);
    for (int i = 1; i <= 2; i++) {
        assert(call("H264DECBegin", {work}) == 0);
        memset(ppc_mem + image, 0xcc, 256 * 24 + 1);
        assert(call("H264DECSetBitstream", {work, stream, sizeof(red)}) == 0);
        assert(call("H264DECExecute", {work, image}) == 0xe4);
        assert(frames == i && ppc_mem[image + 256 * 24] == 0xcc);
        assert(call("H264DECEnd", {work}) == 0 && frames == i);
    }
    assert(call("H264DECBegin", {work}) == 0);
    assert(call("H264DECSetParam", {work, 0x70000001, 0x5678}) == 0);
    st8(0x110, 0);
    assert(call("H264DECSetParam", {work, 0x20000002, 0x110}) == 0);
    assert(call("H264DECSetBitstream", {work, stream, sizeof(red)}) == 0);
    assert(call("H264DECExecute", {work, image}) == 0xe4 && frames == 2);
    assert(call("H264DECFlush", {work}) == 0 && frames == 3);
    assert(call("H264DECSetBitstream", {work, stream, sizeof(red)}) == 0);
    assert(call("H264DECExecute", {work, image}) == 0xe4);
    assert(call("H264DECEnd", {work}) == 0 && frames == 4);
    buffered = true;
    frames = 0;
    memcpy(ppc_mem + stream, reordered, sizeof(reordered));
    assert(call("H264DECFindDecstartpoint", {stream, sizeof(reordered), 0x114}) == 0 && ld32(0x114) == 6);
    assert(call("H264DECFindIdrpoint", {stream, 43, 0x114}) != 0);
    assert(call("H264DECFindIdrpoint", {stream, sizeof(reordered), 0x114}) == 0 && ld32(0x114) == 6);
    assert(call("H264DECCheckSkipableFrame", {stream, 67, 0x114}) == 0 && ld32(0x114) == 0);
    assert(call("H264DECCheckSkipableFrame", {stream + 84, 17, 0x114}) == 0 && ld32(0x114) == 1);
    assert(call("H264DECSetParam_OUTPUT_PER_FRAME", {work, 0}) == 0);
    assert(call("H264DECBegin", {work}) == 0);
    constexpr uint32_t offsets[] = {0, 67, 84, sizeof(reordered)};
    constexpr int order[] = {0, 2, 1};
    for (int i = 0; i < 3; i++) {
        uint32_t size = offsets[i + 1] - offsets[i];
        assert(call("H264DECCheckDecunitLength", {work, stream, sizeof(reordered), offsets[i], 0x114}) == 0);
        assert(ld32(0x114) == size);
        assert(call("H264DECSetBitstream", {work, stream + offsets[i], size}, order[i] + 1.25) == 0);
        assert(call("H264DECExecute", {work, buffers[order[i]]}) == 0xe4);
    }
    assert(frames == 0);
    // The Menu asks for the next unit at the end of a launch movie before rewinding.
    assert(call("H264DECCheckDecunitLength", {work, stream, sizeof(reordered), sizeof(reordered), 0x114}) == 0x01000000);
    assert(call("H264DECCheckDecunitLength", {work, stream, sizeof(reordered), sizeof(reordered) + 1, 0x114}) == 0x01010000);
    assert(call("H264DECEnd", {work}) == 0 && frames == 3);
    // After Begin, the P-frame decodes nothing and keeps no image until an IDR picture or a recovery point.
    buffered = false;
    record_images = true;
    frames = 0;
    auto execute = [&](uint32_t start, uint32_t end, uint32_t destination = image) {
        assert(call("H264DECSetBitstream", {work, stream + start, end - start}) == 0);
        return call("H264DECExecute", {work, destination});
    };
    // Executes an SEI unit followed by the P-frame.
    auto execute_sei = [&](const uint8_t *sei, uint32_t size) {
        memcpy(ppc_mem + stream, sei, size);
        memcpy(ppc_mem + stream + size, reordered + 67, 84 - 67);
        return execute(0, size + 84 - 67);
    };
    assert(call("H264DECBegin", {work}) == 0);
    assert(execute(67, 84) == 0x01100000);
    assert(call("H264DECEnd", {work}) == 0 && frames == 0);
    assert(call("H264DECBegin", {work}) == 0);
    assert(execute(67, 84) == 0x01100000 && execute(0, 67) == 0xe4 && execute(67, 84) == 0xe4);
    assert(call("H264DECEnd", {work}) == 0 && frames == 2);
    frames = 0;
    assert(call("H264DECBegin", {work}) == 0);
    assert(execute_sei(user_data, sizeof(user_data)) == 0x01100000);
    // h264.rpl never starts at a recovery point that needs more frames, so these keep no image either.
    for (int i = 0; i < 6; i++) assert(execute_sei(later_recovery, sizeof(later_recovery)) == 0x01100000);
    assert(execute_sei(recovery, sizeof(recovery)) == 0xe4);
    assert(call("H264DECEnd", {work}) == 0 && frames == 1);
    st32(0x110, 1);
    assert(call("H264DECSetParam", {work, 0x20000030, 0x110}) == 0);
    assert(call("H264DECBegin", {work}) == 0);
    assert(execute(sizeof(recovery), sizeof(recovery) + 84 - 67) == 0xe4);
    assert(call("H264DECEnd", {work}) == 0 && frames == 2);
    st32(0x110, 0);
    assert(call("H264DECSetParam", {work, 0x20000030, 0x110}) == 0);
    // h264.rpl reads the recovery count without looking at the payload size.
    assert(call("H264DECBegin", {work}) == 0);
    assert(execute_sei(empty_recovery, sizeof(empty_recovery)) == 0xe4);
    assert(call("H264DECEnd", {work}) == 0 && frames == 3);
    // A picture that fails to decode starts nothing, and after one the P-frame has to wait again.
    memcpy(ppc_mem + stream, reordered, sizeof(reordered));
    constexpr uint8_t broken[] = {0x00, 0x00, 0x01, 0x65};
    memcpy(ppc_mem + stream + sizeof(reordered), broken, sizeof(broken));
    assert(call("H264DECBegin", {work}) == 0);
    assert(execute(sizeof(reordered), sizeof(reordered) + sizeof(broken)) == 0x01000000);
    assert(execute(67, 84) == 0x01100000);
    assert(execute(0, 67) == 0xe4 && execute(67, 84) == 0xe4);
    assert(execute(sizeof(reordered), sizeof(reordered) + sizeof(broken)) == 0x01000000);
    assert(execute(67, 84) == 0x01100000);
    assert(call("H264DECEnd", {work}) == 0 && frames == 5);
    // A new decoder reads the parameter sets and the picture from separate units.
    assert(call("H264DECClose", {work}) == 0);
    assert(call("H264DECOpen", {work}) == 0 && call("H264DECBegin", {work}) == 0);
    assert(execute(6, 33) == 0x01100000 && execute(33, 43) == 0x01100000 && execute(43, 67) == 0xe4);
    assert(call("H264DECEnd", {work}) == 0 && frames == 6);
    // Of two fields in separate units, only the first keeps its image, with or without its second field.
    memcpy(ppc_mem + stream, fields, sizeof(fields));
    constexpr uint32_t second = 0x1000000, third = 0x1010000;
    for (uint32_t per_frame : {1u, 0u}) {
        assert(call("H264DECSetParam_OUTPUT_PER_FRAME", {work, per_frame}) == 0);
        images.clear();
        assert(call("H264DECBegin", {work}) == 0);
        assert(execute(0, 24, image) == 0xe4 && execute(24, 32, third) == 0x01100000);
        assert(execute(32, 40, second) == 0xe4 && execute(40, 48, third) == 0x01100000);
        assert(call("H264DECEnd", {work}) == 0 && images == (std::vector<uint32_t>{image, second}));
        images.clear();
        assert(call("H264DECBegin", {work}) == 0);
        assert(execute(0, 24, image) == 0xe4 && execute(32, 40, second) == 0xe4);
        assert(call("H264DECEnd", {work}) == 0 && images == (std::vector<uint32_t>{image, second}));
        // Both fields in one unit.
        images.clear();
        assert(call("H264DECBegin", {work}) == 0);
        assert(execute(0, 32, image) == 0xe4 && execute(32, 48, second) == 0xe4);
        assert(call("H264DECEnd", {work}) == 0 && images == (std::vector<uint32_t>{image, second}));
    }
    assert(call("H264DECClose", {work}) == 0);
    assert(!allocations);
}
