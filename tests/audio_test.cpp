// Exercise the AX aux callback interface with synthetic guest memory and an effect callback.
#include "kernel.h"
#include "runtime.h"
#include <cassert>
#include <chrono>
#include <ctime>
#include <functional>

// The audio thread's clock, which only the callbacks and the wait between frames move.
int64_t g_now = 0;
int test_clock(clockid_t, timespec *now) {
    *now = {g_now / 1000000000, g_now % 1000000000};
    return 0;
}
#define clock_gettime test_clock

inline HleFunction::HleFunction(const char *, ppc_func_t *) {}
inline kernel::HostDriverRegistration::HostDriverRegistration(const HostDriver &) {}
#include "../runtime/audio.cpp"
#undef clock_gettime

__thread uint8_t *ppc_mem;
__thread Process *tls_process;
void ppc_no_process(const char *) { abort(); }
size_t process_local_register(void *(*)(), void (*)(void *)) { return 0; }
Process::Process(bool) {}
Process::~Process() {}

#include <sys/mman.h>

// Samples per frame the aux callback is to receive.
int g_aux_samples = kFrameSamples;

// Voice stealing: guest addresses of the interrupt functions and the drop callbacks, and what
// the callbacks saw.
constexpr uint32_t kDisableInterrupts = 0x3000, kRestoreInterrupts = 0x3004;
constexpr uint32_t kDropCallback = 0x3100, kDropCallbackEx = 0x3104;
int g_interrupt_depth = 0;
struct DropCall {
    uint32_t function, voice, context, reason;
    int interrupt_depth;
    // The voice's owner when the callback ran.
    uint32_t owner_context, owner_priority;
};
std::vector<DropCall> g_drops;
bool g_free_in_drop = false;
// Runs inside the drop callbacks, where the runtime lock is released.
std::function<void(PPCContext *)> g_drop_hook;

namespace kernel {
bool runs_coreinit() { return false; }
} // namespace kernel
void sched_enter() {}
void sched_leave() {}
bool guest_is_paused() { return false; }
uint64_t guest_pause_generation() { return 0; }
void guest_on_pause(void (*)(bool), bool) {}
void interrupts_block() {}
void interrupts_unblock() {}

// The audio thread's callbacks, and what runs while it waits for the next frame.
std::function<void(PPCContext *, uint32_t)> g_frame_hook;
std::function<void()> g_idle_hook;
struct StopAudioThread {};
void system_thread_sleep_host(PPCContext *, std::chrono::nanoseconds duration) {
    g_idle_hook();
    g_now += duration.count();
}
uint32_t hle_address(const char *name) {
    return strcmp(name, "OSDisableInterrupts") == 0 ? kDisableInterrupts : kRestoreInterrupts;
}
void log_line(const char *, ...) {}
// Only a first AXInit reaches these, and the tests start with AX running.
uint32_t Arena::alloc(uint32_t, int32_t) { abort(); }
GuestThread *current_thread() { abort(); }
void start_system_thread(const char *, void (*)(PPCContext *), int, uint32_t) { abort(); }
PPCContext *kernel::running_context() { abort(); }
constexpr uint32_t kMemorySize = 0x8000, kVoiceBlock = 0x1000;
uint8_t *mapped_memory(uint32_t addr, uint32_t size) {
    return uint64_t(addr) + size <= kMemorySize ? ppc_mem + addr : nullptr;
}

uint32_t drop_call(PPCContext *c, uint32_t address, uint32_t voice_addr, uint32_t context, uint32_t reason) {
    if (address == kDisableInterrupts) return g_interrupt_depth++ == 0;
    if (address == kRestoreInterrupts) {
        if (voice_addr) g_interrupt_depth = 0;
        return 0;
    }
    Voice *voice = voice_at(voice_addr);
    assert(voice);
    g_drops.push_back({address, voice_addr, context, reason, g_interrupt_depth, voice->context, voice->priority});
    if (g_drop_hook) g_drop_hook(c);
    if (g_free_in_drop) {
        c->r[3] = voice_addr;
        impl_AXFreeVoice(c);
    }
    return 0;
}

uint32_t guest_call(PPCContext *c, uint32_t address, uint32_t pointers, uint32_t context, uint32_t info, uint32_t) {
    if (g_frame_hook) {
        g_frame_hook(c, address);
        return 0;
    }
    if (address == 0x1200) {
        assert(ld16(pointers + 4) == 6 && ld16(pointers + 6) == 96);
        st32(ld32(ld32(pointers)), 300);
        return 0;
    }
    if (address == 0x1300) {
        assert(ld16(pointers + 4) == 14 && ld16(pointers + 6) == 144);
        uint32_t channels = ld32(pointers);
        assert(ld32(ld32(channels) + 4) > 0);
        assert(ld32(ld32(channels + 13 * 4)) == 0);
        st32(ld32(channels + 6 * 4), 2000);
        return 0;
    }
    if (address != 0x1000) return drop_call(c, address, pointers, context, info);
    assert(context == 0x2000);
    assert(ld32(info) == 6);
    assert(ld32(info + 4) == (uint32_t)g_aux_samples);
    for (int channel = 0; channel < 6; channel++) {
        uint32_t buffer = ld32(pointers + 4 * channel);
        assert(buffer == 128u + 576u * channel);
        for (int sample = 0; sample < g_aux_samples; sample++) {
            uint32_t sample_address = buffer + 4 * sample;
            assert((int32_t)ld32(sample_address) == -100 - 10 * channel - sample);
            st32(sample_address, 200 + 20 * channel + sample);
        }
        if (g_aux_samples < kOutputSamples) assert(ld32(buffer + 4 * g_aux_samples) == 0x12345678);
    }
    // Leave the last two entries cleared for the next callback.
    st32(pointers + 4 * 4, 0);
    st32(pointers + 4 * 5, 0);
    return 0;
}

// Calls a host function with a context holding the arguments.
uint32_t call(void (*function)(PPCContext *), std::initializer_list<uint32_t> args, double f1 = 0.0) {
    PPCContext c{};
    int reg = 3;
    for (uint32_t arg : args) c.r[reg++] = arg;
    c.f[1] = f1;
    function(&c);
    return c.r[3];
}

// The 48 kHz renderer (AXInitWithParams with renderer 1): a voice at ratio 1 consumes 144 source
// samples a frame, the aux callbacks get 144 samples, and the main bus is the output unchanged.
void test_48k_renderer(uint8_t *memory) {
    Process process;
    process.mem = memory;
    Ax ax;
    process.locals[0] = &ax;
    ProcessScope scope(&process);
    assert(call(impl_AXGetInputSamplesPerSec, {}) == 32000);
    assert(call(impl_AXGetRendererFreq, {}) == 0);
    assert(call(impl_AXGetInputSamplesPerFrame, {}) == 96);
    ax.frame_samples = kOutputSamples;
    assert(call(impl_AXGetInputSamplesPerSec, {}) == 48000);
    assert(call(impl_AXGetRendererFreq, {}) == 1);
    assert(call(impl_AXGetInputSamplesPerFrame, {}) == 144);

    constexpr uint32_t kData = 3600, kSourceSamples = 200;
    for (uint32_t n = 0; n < kSourceSamples; n++) st16(kData + 2 * n, (uint16_t)(n * 10));
    Voice &voice = ax.voices[0];
    voice.addr = ax.voice_block = 4000;
    voice.acquired = voice.running = true;
    call(impl_AXSetVoiceSrcType, {voice.addr, 1});
    voice.data = kData;
    voice.end_offset = kSourceSamples - 1;
    voice.mix[kTv][0][0] = Ramp{1.0f, 0.0f};
    Bus buses[kDevices][kBuses] = {};
    mix_voices(ax, buses, kOutputSamples);
    assert(voice.current == kOutputSamples);
    // Linear SRC reads the oldest sample in the four-sample window.
    for (int n = 3; n < kOutputSamples; n++) assert(buses[kTv][0][0][n] == (n - 3) * 10.0f);

    ax.callback_data = 16;
    ax.bus_pointers[kTv] = 32;
    assert(call(impl_AXRegisterAuxCallback, {kTv, 0, 1, 0x1000, 0x2000}) == 0);
    assert(call(impl_AXSetAuxReturnVolume, {kTv, 0, 1, 0}) == 0);
    assert(call(impl_AXGetAuxCallback, {kTv, 0, 1, 64, 68}) == 0);
    assert(ld32(64) == 0x1000 && ld32(68) == 0x2000);
    assert(call(impl_AXGetAuxCallback, {kTv, 0, 3, 64, 68}) == uint32_t(-5));
    assert(call(impl_AXGetAuxCallback, {kTv, 1, 0, 64, 68}) == uint32_t(-2));
    assert(call(impl_AXGetAuxCallback, {3, 0, 0, 64, 68}) == uint32_t(-1));
    assert(call(impl_AXRegisterAuxCallback, {1, 1, 2, 0x3000, 0x4000}) == 0);
    assert(call(impl_AXGetAuxCallback, {1, 0, 2, 64, 68}) == 0 && !ld32(64) && !ld32(68));
    assert(call(impl_AXGetAuxCallback, {1, 1, 2, 64, 68}) == 0 && ld32(64) == 0x3000 && ld32(68) == 0x4000);
    for (int channel = 0; channel < 6; channel++) {
        ax.bus_samples[kTv][channel] = 128 + 576 * channel;
        st32(ax.bus_pointers[kTv] + 4 * channel, ax.bus_samples[kTv][channel]);
        for (int sample = 0; sample < kOutputSamples; sample++)
            buses[kTv][2][channel][sample] = -100 - 10 * channel - sample;
    }
    OutputBus output[kDevices] = {};
    g_aux_samples = kOutputSamples;
    PPCContext c{};
    run_effects(ax, &c, buses, output, nullptr, kOutputSamples);
    g_aux_samples = kFrameSamples;
    for (int n = 0; n < kOutputSamples; n++) assert(output[kTv][0][n] == buses[kTv][0][0][n]);
}

// AXSetVoiceSrcRatio as snd_core: 0 to 8 is set, above 8 sets 8 and returns -2, below 0 sets 0
// and returns -1.
void test_src_ratio(uint8_t *memory) {
    Process process;
    process.mem = memory;
    Ax ax;
    process.locals[0] = &ax;
    ProcessScope scope(&process);
    Voice &voice = ax.voices[0];
    voice.addr = ax.voice_block = 4000;
    assert(call(impl_AXSetVoiceSrcRatio, {voice.addr}, 2.0) == 0);
    assert(voice.ratio == 0x20000);
    assert((int32_t)call(impl_AXSetVoiceSrcRatio, {voice.addr}, -0.5) == -1);
    assert(voice.ratio == 0);
    assert((int32_t)call(impl_AXSetVoiceSrcRatio, {voice.addr}, 9.0) == -2);
    assert(voice.ratio == 0x80000);
    assert(call(impl_AXSetVoiceSrcRatio, {voice.addr}, 0.0) == 0);
    assert(voice.ratio == 0);
    assert(call(impl_AXSetVoiceSrcRatio, {voice.addr}, 8.0) == 0);
    assert(voice.ratio == 0x80000);
}

void test_drcvs_mode(uint8_t *memory) {
    Process process;
    process.mem = memory;
    Ax ax;
    process.locals[0] = &ax;
    ProcessScope scope(&process);
    constexpr uint32_t kMode = 0x380;
    st32(kMode, 0xdeadbeef);
    assert(call(impl_AXSetDRCVSMode, {2}) == 0);
    assert(call(impl_AXSetDRCVSMode, {3}) == uint32_t(-13));
    assert(call(impl_AXGetDRCVSMode, {kMode}) == 0);
    assert(ld32(kMode) == 2);
    assert(call(impl_AXSetDRCVSMode, {0}) == 0);
    assert(call(impl_AXGetDRCVSMode, {kMode}) == 0);
    assert(ld32(kMode) == 0);
}

// AXSetVoiceDeviceMix sets one device's ramps, and the mixer then takes just the buses that sound.
void test_device_mix(uint8_t *memory) {
    Process process;
    process.mem = memory;
    Ax ax;
    process.locals[0] = &ax;
    ProcessScope scope(&process);
    ax.voice_block = kVoiceBlock;
    Voice &voice = ax.voices[0];
    voice.addr = kVoiceBlock;
    voice.acquired = true;
    constexpr uint32_t kMix = 0x380;
    memset(memory + kMix, 0, kMaxChannels * 16);
    auto bit = [](int device, int channel, int bus) {
        return 1ull << ((device * kMaxChannels + channel) * kBuses + bus);
    };
    // The first call also takes in what the other device had.
    voice.mix[1][1][2] = Ramp{0.5f, 0.0f};
    st16(kMix + 1 * 16 + 2 * 4, 0x4000);
    call(impl_AXSetVoiceDeviceMix, {voice.addr, kTv, 0, kMix});
    assert(voice.mix[kTv][1][2].value == 0.5f && voice.mix_mask_valid);
    assert(voice.active_mix_mask == (bit(kTv, 1, 2) | bit(1, 1, 2)));
    st16(kMix + 1 * 16 + 2 * 4, 0);
    st16(kMix, 0x8000);
    call(impl_AXSetVoiceDeviceMix, {voice.addr, kTv, 0, kMix});
    assert(voice.mix[kTv][0][0].value == 1.0f && voice.mix[kTv][1][2].silent());
    assert(voice.active_mix_mask == (bit(kTv, 0, 0) | bit(1, 1, 2)));
}

// With every voice taken, AXAcquireVoiceEx takes the oldest voice of the lowest priority below its
// own and runs the old owner's callbacks with interrupts disabled before handing the voice over.
void test_voice_steal(uint8_t *memory) {
    Process process;
    process.mem = memory;
    Ax ax;
    process.locals[0] = &ax;
    ProcessScope scope(&process);
    PPCContext c{};
    ax.voice_block = kVoiceBlock;
    for (uint32_t n = 0; n < kVoiceCount; n++) ax.voices[n].addr = kVoiceBlock + kVoiceStructSize * n;
    // Voices 0 to 2 at priority 5 with Ex callbacks, the rest at priority 20 with plain ones.
    for (uint32_t n = 0; n < kVoiceCount; n++) {
        bool ex = n < 3;
        uint32_t addr =
            ex ? acquire(&c, 5, 0, kDropCallbackEx, 0x7000 + n) : acquire(&c, 20, kDropCallback, 0, 0x7000 + n);
        assert(addr == ax.voices[n].addr);
    }
    assert(acquire(&c, 5, 0, 0, 0) == 0);
    assert(g_drops.empty());

    // Voice 0 moves to the head of its list: voice 1 is now the oldest at priority 5.
    call(impl_AXSetVoicePriority, {ax.voices[0].addr, 5});
    assert(acquire(&c, 10, 0, kDropCallbackEx, 0x8000) == ax.voices[1].addr);
    assert(g_drops.size() == 1);
    DropCall drop = g_drops[0];
    assert(drop.function == kDropCallbackEx && drop.voice == ax.voices[1].addr);
    assert(drop.context == 0x7001 && drop.reason == 0 && drop.interrupt_depth == 1);
    assert(drop.owner_context == 0x7001 && drop.owner_priority == 5);
    assert(g_interrupt_depth == 0);
    assert(ax.voices[1].context == 0x8000 && ax.voices[1].priority == 10 && !ax.voices[1].dropping);

    // A plain callback gets only the voice. Freeing the voice from it is ignored.
    for (uint32_t n : {0u, 1u, 2u}) call(impl_AXSetVoicePriority, {ax.voices[n].addr, 30});
    g_drops.clear();
    g_free_in_drop = true;
    assert(acquire(&c, 25, kDropCallback, 0, 0x9000) == ax.voices[3].addr);
    g_free_in_drop = false;
    assert(g_drops.size() == 1 && g_drops[0].function == kDropCallback && g_drops[0].owner_priority == 20);
    assert(ax.voices[3].acquired && ax.voices[3].context == 0x9000 && ax.voices[3].callback == kDropCallback);
    g_drops.clear();
}

// Fills every voice with a running owner at priority 5 (voice 0 the oldest), each playing
// audible samples, so the next acquire at a higher priority steals voice 0.
void fill_running_voices(Ax &ax, PPCContext *c) {
    constexpr uint32_t kData = 3600, kSourceSamples = 200;
    for (uint32_t n = 0; n < kSourceSamples; n++) st16(kData + 2 * n, 1000);
    ax.voice_block = kVoiceBlock;
    for (uint32_t n = 0; n < kVoiceCount; n++) ax.voices[n].addr = kVoiceBlock + kVoiceStructSize * n;
    for (Voice &voice : ax.voices) {
        assert(acquire(c, 5, kDropCallback, 0, 0x7000) == voice.addr);
        voice.running = true;
        voice.data = kData;
        voice.end_offset = kSourceSamples - 1;
        voice.mix[kTv][0][0] = Ramp{1.0f, 0.0f};
    }
}

// The old owner's voice is silent while its drop callbacks run: the audio thread keeps mixing
// meanwhile, since the runtime lock is released.
void test_stolen_voice_is_silent(uint8_t *memory) {
    Process process;
    process.mem = memory;
    Ax ax;
    process.locals[0] = &ax;
    ProcessScope scope(&process);
    PPCContext c{};
    fill_running_voices(ax, &c);
    for (Voice &voice : ax.voices) voice.mix[kTv][0][0] = Ramp{voice.addr == ax.voices[0].addr ? 1.0f : 0.0f, 0.0f};
    int mixed_in_callback = 0;
    g_drop_hook = [&](PPCContext *) {
        static Bus buses[kDevices][kBuses];
        memset(buses, 0, sizeof buses);
        mix_voices(ax, buses, kFrameSamples);
        for (int n = 0; n < kFrameSamples; n++) mixed_in_callback += buses[kTv][0][0][n] != 0.0f;
    };
    assert(acquire(&c, 10, 0, 0, 0x8000) == ax.voices[0].addr);
    g_drop_hook = nullptr;
    g_drops.clear();
    assert(mixed_in_callback == 0);
    assert(!ax.voices[0].running);
}

// AXQuit resets the voice while its drop callbacks run and another owner takes it: the first
// acquire gives up instead of overwriting the new owner.
void test_stolen_voice_reset_by_quit(uint8_t *memory) {
    Process process;
    process.mem = memory;
    Ax ax;
    process.locals[0] = &ax;
    ProcessScope scope(&process);
    PPCContext c{};
    fill_running_voices(ax, &c);
    uint32_t inner = 0;
    g_drop_hook = [&](PPCContext *hook) {
        g_drop_hook = nullptr;
        impl_AXQuit(hook);
        inner = acquire(hook, 1, kDropCallback, 0, 0xB000);
    };
    assert(acquire(&c, 10, 0, 0, 0x8000) == 0);
    g_drops.clear();
    assert(inner == ax.voices[0].addr);
    assert(ax.voices[0].acquired && ax.voices[0].context == 0xB000 && ax.voices[0].priority == 1);
}

// AXSetVoiceSrc accepts a full 16.16 ratio, unlike the floating-point setter.
void test_src_block(uint8_t *memory) {
    Process process;
    process.mem = memory;
    Ax ax;
    process.locals[0] = &ax;
    ProcessScope scope(&process);
    Voice &voice = ax.voices[0];
    voice.addr = ax.voice_block = 4000;
    st32(100, 0xFFFF0000);
    st16(104, 0);
    call(impl_AXSetVoiceSrc, {voice.addr, 100});
    assert(voice.ratio == 0xFFFF0000);
    st32(100, 0x00018000);
    call(impl_AXSetVoiceSrc, {voice.addr, 100});
    assert(voice.ratio == 0x18000);
}

// The ADPCM predictor sum exceeds 32 bits with extreme coefficients and history and must clamp.
void test_adpcm_overflow(uint8_t *memory) {
    Process process;
    process.mem = memory;
    Ax ax;
    process.locals[0] = &ax;
    ProcessScope scope(&process);
    constexpr uint32_t kData = 3600;
    // Frame header 0x0F (predictor 0, scale 15), then a byte whose first nibble is 7.
    st8(kData, 0x0F);
    st8(kData + 1, 0x70);
    Voice &voice = ax.voices[0];
    voice.addr = 4000;
    voice.acquired = voice.running = true;
    voice.data = kData;
    voice.format = kFormatAdpcm;
    voice.end_offset = 15;
    voice.current = 2;
    voice.src_type = 0;
    voice.pred_scale = 0x0F;
    voice.coefficients[0] = voice.coefficients[1] = -32768;
    voice.history[0] = voice.history[1] = -32768;
    voice.mix[kTv][0][0] = Ramp{1.0f, 0.0f};
    Bus buses[kDevices][kBuses] = {};
    mix_voices(ax, buses, 4);
    assert(buses[kTv][0][0][0] == 32767.0f);
}

void test_voice_offsets_before_data(uint8_t *memory) {
    Process process;
    process.mem = memory;
    Ax ax;
    process.locals[0] = &ax;
    ProcessScope scope(&process);
    Voice &voice = ax.voices[0];
    voice.addr = ax.voice_block = 4000;
    voice.acquired = voice.running = true;
    voice.src_type = 0;
    constexpr uint32_t data = 3600, earlier = data - 8;
    voice.data = data;
    voice.format = kFormatAdpcm;
    voice.streaming = voice.loop = true;
    voice.current = voice.end_offset = 15;
    st8(data + 7, 0x04);
    st8(earlier + 1, 0x3E);
    call(impl_AXSetVoiceLoopOffsetEx, {voice.addr, 2, earlier});
    float out[3];
    assert(render(voice, out, 3) == 3);
    assert(out[0] == 4 && out[1] == 3 && out[2] == -2);
    assert(voice.loop_count == 1);
    assert(call(impl_AXGetVoiceCurrentOffsetEx, {voice.addr, earlier}) == 4);

    voice.streaming = voice.loop = false;
    st8(earlier, 1);
    call(impl_AXSetVoiceCurrentOffsetEx, {voice.addr, 0, earlier});
    assert(render(voice, out, 2) == 2);
    assert(out[0] == 6 && out[1] == -4);

    st16(data - 2, 0x127F);
    st16(data, 0x3400);
    voice.format = kFormatPcm16;
    call(impl_AXSetVoiceCurrentOffsetEx, {voice.addr, 0, data - 2});
    assert(render(voice, out, 2) == 2);
    assert(out[0] == 0x127F && out[1] == 0x3400);
    voice.format = kFormatPcm8;
    call(impl_AXSetVoiceCurrentOffsetEx, {voice.addr, 0, data - 1});
    call(impl_AXSetVoiceEndOffsetEx, {voice.addr, 0, data - 1});
    assert(render(voice, out, 2) == 1);
    assert(out[0] == 0x7F00 && !voice.running);
}

// A sample offset before the start of guest memory wraps to its end, and never reads the host's memory.
void test_voice_offsets_wrap() {
    constexpr size_t kBelow = 0x2000, kWindow = size_t{1} << 32, kTop = 0x1000;
    uint8_t *map = (uint8_t *)mmap(nullptr, kBelow + kWindow, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(map != MAP_FAILED);
    uint8_t *memory = map + kBelow;
    memset(map, 0x5E, kBelow);
    memset(memory + kWindow - kTop, 0x12, kTop);
    Process process;
    process.mem = memory;
    Ax ax;
    process.locals[0] = &ax;
    {
        ProcessScope scope(&process);
        for (uint16_t format : {kFormatPcm16, kFormatPcm8, kFormatAdpcm}) {
            Voice voice{};
            voice.addr = 0x4000;
            voice.acquired = voice.running = true;
            voice.src_type = 0;
            voice.data = 0x100;
            voice.format = format;
            voice.current = uint32_t(-0x410);
            voice.end_offset = 0x1000;
            float out;
            assert(render(voice, &out, 1) == 1);
            if (format == kFormatPcm16) assert(out == 0x1212);
            if (format == kFormatPcm8) assert(out == 0x1200);
            if (format == kFormatAdpcm) assert(voice.pred_scale == 0x12);
        }
    }
    munmap(map, kBelow + kWindow);
}

void test_stream_lifetime(uint8_t *memory) {
    assert(SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy"));
    Process process;
    process.mem = memory;
    ProcessScope scope(&process);
    SDL_AudioDeviceID device;
    SDL_AudioSpec format;
    {
        Ax ax;
        process.locals[0] = &ax;
        start_stream(ax);
        assert(ax.stream);
        device = SDL_GetAudioStreamDevice(ax.stream->own.get());
        assert(SDL_GetAudioDeviceFormat(device, &format, nullptr));
        call(impl_AXQuit, {});
        assert(!ax.stream && ax.reopen && !SDL_GetAudioDeviceFormat(device, &format, nullptr));
        start_stream(ax);
        assert(ax.stream && !ax.playing && !ax.reopen);
        device = SDL_GetAudioStreamDevice(ax.stream->own.get());
        assert(SDL_GetAudioDeviceFormat(device, &format, nullptr));
    }
    assert(!SDL_GetAudioDeviceFormat(device, &format, nullptr));
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
}

void test_device_output() {
    uint8_t memory[16384]{};
    Process process;
    process.mem = memory;
    Ax ax;
    process.locals[0] = &ax;
    ProcessScope scope(&process);
    ax.initialized = ax.started = true;
    ax.callback_data = 16;
    ax.post_pointers = 128;
    ax.silent_channels = 8192;
    for (int d = 0; d < kDevices; ++d) {
        ax.dma[d] = 11000 + d * kDmaBytes;
        ax.bus_pointers[d] = 32 + 32 * d;
        for (int ch = 0; ch < kChannels[d]; ++ch) ax.bus_samples[d][ch] = 256 + (d * 6 + ch) * 576;
    }
    assert(call(impl_AXSetDeviceUpsampleStage, {2, 1}) == UINT32_MAX);
    assert(!call(impl_AXSetDeviceUpsampleStage, {0, 1}));
    assert(!call(impl_AXGetDeviceUpsampleStage, {0, 96}) && ld32(96) == 1);
    assert(!call(impl_AXRegisterDeviceFinalMixCallback, {0, 0x1200}));
    assert(!call(impl_AXRegisterPostFinalMixCallback, {0x1300}));
    assert(!call(impl_AXGetPostFinalMixCallback, {96}) && ld32(96) == 0x1300);
    PPCContext cpu{};
    Bus buses[kDevices][kBuses]{};
    OutputBus output[kDevices]{};
    uint8_t dirty = 0;
    run_effects(ax, &cpu, buses, output, nullptr, kFrameSamples, &dirty);
    assert(dirty == 1);
    assert(output[1][0][0] == 2000);
    publish_dma(ax, output);
    assert(call(impl_AI2GetDMAStartAddr, {}) == ax.dma[1]);
    assert(call(impl_AI2GetDMALength, {}) == kDmaBytes);
    assert(call(impl_AXGetDeviceFinalOutput, {1, 13000, kDmaBytes - 1, 100}) == uint32_t(-11));
    assert(call(impl_AXGetDeviceFinalOutput, {1, 13000, kDmaBytes, 100}) == 0);
    assert(ld16(13000) == 2000 && ld32(100) == 2 && ld32(116) == kDmaBytes);
}

constexpr uint32_t kAppCallback = 0x2100, kAuxCallback = 0x2200, kFinalMix = 0x2300, kPostMix = 0x2400,
                   kExceed = 0x2500;

// Runs `frames` frames of the audio thread. The callbacks go to `hook`, and `idle` runs after each frame.
void run_frames(int frames, std::function<void(PPCContext *, uint32_t)> hook, std::function<void()> idle = [] {}) {
    g_now = 0;
    g_frame_hook = std::move(hook);
    g_idle_hook = [&, idle] {
        idle();
        if (--frames == 0) throw StopAudioThread{};
    };
    PPCContext c{};
    try {
        audio_thread(&c);
    } catch (StopAudioThread) {}
    g_frame_hook = nullptr;
}

void test_frame_order() {
    std::vector<uint8_t> memory(32768);
    Process process;
    process.mem = memory.data();
    Ax ax;
    process.locals[0] = &ax;
    ProcessScope scope(&process);
    ax.initialized = ax.started = true;
    ax.callback_data = 16;
    ax.post_pointers = 128;
    ax.silent_channels = 8192;
    for (int d = 0; d < kDevices; ++d) {
        ax.dma[d] = 11000 + d * kDmaBytes;
        ax.bus_pointers[d] = 32 + 32 * d;
        for (int ch = 0; ch < kChannels[d]; ++ch) ax.bus_samples[d][ch] = 256 + (d * 6 + ch) * 576;
    }
    constexpr uint32_t kData = 20000, kSourceSamples = 2000;
    for (uint32_t n = 0; n < kSourceSamples; n++) st16(kData + 2 * n, 1000);
    Voice &voice = ax.voices[0];
    voice.addr = ax.voice_block = 15000;
    voice.acquired = true;
    voice.src_type = 0;
    voice.data = kData;
    voice.end_offset = kSourceSamples - 1;
    voice.mix[kTv][0][0] = Ramp{1.0f, 0.0f};
    const uint32_t sample = ax.bus_samples[kTv][0] + 4 * 100, dma = ax.dma[kTv] + 4 * 100;
    ax.frame_callbacks.push_back(kAppCallback);
    call(impl_AXRegisterAuxCallback, {kTv, 0, 0, kAuxCallback, 0});
    call(impl_AXRegisterDeviceFinalMixCallback, {kTv, kFinalMix});
    call(impl_AXRegisterPostFinalMixCallback, {kPostMix});
    call(impl_AXRegisterExceedCallback, {kExceed});

    // The app callbacks come before the final mix, as on the console. The app callback sees the output of
    // the frame before it, and the final mix hears a voice that the app callback of its own frame started,
    // changed or stopped.
    std::vector<uint32_t> calls;
    int frame = 0;
    run_frames(4, [&](PPCContext *, uint32_t address) {
        calls.push_back(address);
        if (address == kAppCallback) {
            const int previous[] = {0, 1000, 500, 0};
            assert(int16_t(ld16(dma)) == previous[frame]);
            if (frame == 0) call(impl_AXSetVoiceState, {voice.addr, 1});
            if (frame == 1) voice.volume.value = 0.5f;
            if (frame == 2) call(impl_AXSetVoiceState, {voice.addr, 0});
            frame++;
        }
        if (address == kFinalMix) {
            const int heard[] = {1000, 500, 0, 0};
            assert(int32_t(ld32(sample)) == heard[frame - 1]);
        }
    });
    const std::vector<uint32_t> order = {kAppCallback, kAuxCallback, kFinalMix, kPostMix};
    assert(calls.size() == 4 * order.size());
    for (size_t n = 0; n < calls.size(); n++) assert(calls[n] == order[n % order.size()]);

    // The exceed callback counts the time of the whole frame, wherever it is spent.
    for (uint32_t slow : {kAppCallback, kFinalMix}) {
        int64_t cost = 2999999;
        calls.clear();
        auto spend = [&](PPCContext *, uint32_t address) {
            calls.push_back(address);
            if (address == slow) g_now += cost;
        };
        run_frames(1, spend);
        assert(calls == order);
        cost++;
        calls.clear();
        // This frame is late, so the next one follows without a wait.
        run_frames(1, [&](PPCContext *c, uint32_t address) {
            spend(c, address);
            if (address == kExceed) cost = 0;
        });
        assert(calls.size() == 2 * order.size() + 1 && calls[order.size()] == kExceed);
    }

    // The app callback wakes a producer that renders one buffer while the audio thread waits. Each final
    // mix after the first gets a new buffer.
    int requested = 0, ready = 0, taken = 0, underruns = 0;
    run_frames(
        50,
        [&](PPCContext *, uint32_t address) {
            if (address == kAppCallback) requested++;
            if (address != kFinalMix) return;
            if (ready == taken) {
                underruns++;
            } else {
                taken++;
            }
            st32(sample, taken);
        },
        [&] {
            assert(int16_t(ld16(dma)) == taken);
            while (ready < requested) ready++;
        });
    assert(underruns == 1 && taken == 49);

    // A final mix callback that an app callback removes does not run again.
    frame = 0;
    int mixed = 0;
    run_frames(5, [&](PPCContext *, uint32_t address) {
        if (address == kAppCallback && ++frame == 3) call(impl_AXRegisterDeviceFinalMixCallback, {kTv, 0});
        if (address == kFinalMix) {
            mixed++;
            assert(frame < 3);
        }
    });
    assert(frame == 5 && mixed == 2);
}

void test_decode() {
    constexpr uint32_t hdr = 128, data = 256, out = 320;
    st32(hdr, 2);
    st32(hdr + 4, 4);
    st32(hdr + 16, 2);
    st32(hdr + 20, 3);
    st16(data, 0x0178);
    assert(call(impl_AXDecodeAdpcmData, {data, hdr, 4, out}) == 2);
    assert(ld16(out) == 14 && int16_t(ld16(out + 2)) == -16);
    st16(hdr + 12, 1);
    st16(hdr + 68, 2);
    assert(call(impl_AXDecodeAdpcmData, {data, hdr, 4, out}) == 4);
    assert(ld16(out + 4) == 28 && int16_t(ld16(out + 6)) == -32);
    st32(hdr + 4, 5);
    assert(!call(impl_AXDecodeAdpcmData, {data, hdr, 4, out}));
    st16(hdr, kFormatPcm16);
    st32(hdr + 4, 0);
    st32(hdr + 8, 8);
    st32(hdr + 12, 4);
    st32(hdr + 16, 0x1FFFFFF0);
    assert(!call(impl_AXCheckVoiceOffsets, {hdr}));
    st16(hdr, kFormatPcm8);
    assert(call(impl_AXCheckVoiceOffsets, {hdr}));
}

void test_resampler(uint8_t *memory) {
    Process process;
    process.mem = memory;
    Ax ax;
    process.locals[0] = &ax;
    ProcessScope scope(&process);
    Voice &voice = ax.voices[0];
    voice.addr = ax.voice_block = 4000;
    voice.data = 3600;
    voice.end_offset = 1;
    st16(3600, -7777);
    st16(3602, 18333);
    st32(100, 0x8000);
    st16(104, 511);
    const int16_t history[] = {-12345, 22222, -1111, 3210};
    for (int i = 0; i < 4; ++i) st16(106 + 2 * i, history[i]);
    float out[4];

    // The host preference applies only before a guest selects a type; 0 (console) uses four-tap bank 0.
    call(impl_AXSetVoiceSrc, {voice.addr, 100});
    audio_set_resampler(0);
    assert(render(voice, out, 1) == 1 && out[0] * 256 == 2397439);
    call(impl_AXSetVoiceSrc, {voice.addr, 100});
    audio_set_resampler(1);
    assert(render(voice, out, 1) == 1 && out[0] == 1333254 / 256.0f);
    audio_set_resampler(2);
    voice.fraction = 0;
    assert(render(voice, out, 1) == 1 && out[0] == 12445.875f);

    // AX PPC outputs in units of 1/256 sample. At half rate the phase indices
    // alternate between 64 and 0, one unit below the next row.
    constexpr int expected[][4] = {
        {1333254, 5642256, 2655632, -275792},
        {2397439, 1145603, 385119, 21897},
        {2760281, 411948, 240247, 424652},
        {3033666, -293068, 138344, 814206},
    };
    for (uint32_t type = 1; type <= 4; ++type) {
        voice.current = 0;
        call(impl_AXSetVoiceSrcType, {voice.addr, type});
        call(impl_AXSetVoiceSrc, {voice.addr, 100});
        assert(render(voice, out, 1) == 1 && voice.current == 0 && voice.fraction == 33279);
        assert(render(voice, out + 1, 3) == 3 && voice.current == 2 && voice.fraction == 511);
        for (int i = 0; i < 4; ++i) assert(out[i] * 256 == expected[type - 1][i]);
        assert((voice.src_history == std::array<int16_t, 4>{-1111, 3210, -7777, 18333}));
    }

    voice.current = 0;
    call(impl_AXSetVoiceSrcType, {voice.addr, 0});
    auto saved = voice.src_history;
    assert(render(voice, out, 2) == 2 && out[0] == -7777 && out[1] == 18333);
    assert(voice.current == 2 && voice.src_history == saved && voice.fraction == 511);

    call(impl_AXSetVoiceSrcType, {voice.addr, 4});
    voice.ratio = 0;
    voice.fraction = 0x8000;
    for (int value : {-32768, 32767}) {
        voice.src_history.fill(value);
        assert(render(voice, out, 1) == 1 && out[0] == value);
    }
    audio_set_resampler(0);
}

void test_filters(uint8_t *memory) {
    Process process;
    process.mem = memory;
    Ax ax;
    process.locals[0] = &ax;
    ProcessScope scope(&process);
    Voice &voice = ax.voices[0];
    voice.addr = ax.voice_block = 4000;
    voice.data = 3600;
    voice.end_offset = 1;
    voice.src_type = 0;
    st16(3600, 11);
    st16(3602, -7);
    const int16_t biquad[] = {1, 4, -2, 6, -4, 8192, 4096, -8192, 8192, -4096};
    const int16_t lowpass[] = {2, 3, -16384, 8192};
    for (int i = 0; i < 10; ++i) st16(100 + 2 * i, biquad[i]);
    for (int i = 0; i < 4; ++i) st16(120 + 2 * i, lowpass[i]);
    call(impl_AXSetVoiceBiquad, {voice.addr, 100});
    call(impl_AXSetVoiceLpf, {voice.addr, 120});
    float out[2];
    assert(render(voice, out, 2) == 2 && out[0] == 11 && out[1] == -7);

    st16(100, 2);
    st16(120, 1);
    call(impl_AXSetVoiceBiquad, {voice.addr, 100});
    call(impl_AXSetVoiceLpf, {voice.addr, 120});
    voice.current = 0;
    voice.volume = {0.5f, 0.25f};
    assert(render(voice, out, 2) == 2);
    // Envelope 5.5, -5.25. Biquad 8.75, -0.875. Lowpass feeds back -3.
    assert(out[0] == -3.625f && out[1] == -0.3125f);
    assert(voice.biquad_x[0] == -5 && voice.biquad_x[1] == 5);
    assert(voice.biquad_y[0] == 0 && voice.biquad_y[1] == 8 && voice.lowpass_state == 0);
    assert(voice.volume.value == 1);

    voice.current = 0;
    voice.volume = {1, 0};
    st16(3600, 30000);
    st16(3602, 0);
    call(impl_AXSetVoiceBiquadCoefs, {voice.addr, 24576, 0, 0, 8192, 0});
    call(impl_AXSetVoiceLpfCoefs, {voice.addr, 0x8000, 0xc000});
    assert(render(voice, out, 2) == 2);
    assert(out[0] == -45000 && voice.biquad_y[1] == 32767);
    assert(out[1] == 0.5f); // -32767/2 - (-32768)/2
    call(impl_AXComputeLpfCoefs, {1000, 140, 142});
    assert(ld16(140) == 5824 && ld16(142) == 26943);
    call(impl_AXComputeLpfCoefs, {0, 140, 142});
    assert(ld16(140) == 0xffff && ld16(142) == 0x8000);
}

void test_upsampler() {
    Ax ax;
    Bus in{};
    OutputBus out{};
    in[0][0] = 300;
    in[0][1] = -150;
    in[0][95] = 600;
    upsample(ax, kTv, in, out, false);
    // AX uses the float just below 1/3, so the first output truncates below 100.
    assert(out[0][0] == 99 && out[0][1] == 300 && out[0][2] == 0);
    assert(out[0][3] == -100 && out[0][143] == 400);
    in[0][0] = 0;
    upsample(ax, kTv, in, out, false);
    assert(out[0][0] == 400);
    in[0][0] = -2;
    upsample(ax, 1, in, out, false);
    assert(out[0][0] == -1);
    in[0][95] = 0;
    upsample(ax, 1, in, out, true);
    assert(out[0][0] == 399);
    upsample(ax, 1, in, out, true);
    assert(out[0][0] == 0);
}

// Normal reserves max(50, 45 + period) ms, Low less and High more.
void test_latency() {
    audio_set_latency(1);
    for (int period : {0, 5, 10, 21, 40}) {
        const int normal = queue_reserve_ms(period);
        assert(normal == std::max(50, 45 + period));
        audio_set_latency(0);
        const int low = queue_reserve_ms(period);
        audio_set_latency(2);
        const int high = queue_reserve_ms(period);
        audio_set_latency(1);
        assert(low < normal && normal < high);
    }
    audio_set_latency(-5);
    assert(queue_reserve_ms(0) == 25);
    audio_set_latency(9);
    assert(queue_reserve_ms(0) == 100);
    audio_set_latency(1);
}

// The TV's and the GamePad's left channels, 1000 and 2000, in the stereo the host plays.
void test_routing() {
    OutputBus output[kDevices] = {};
    for (int n = 0; n < kOutputSamples; n++) {
        output[kTv][0][n] = 1000;
        output[1][0][n] = 2000;
    }
    int16_t mixed[kOutputSamples * 2];
    const struct {
        int route, left;
    } cases[] = {{kRouteBoth, 1500}, {kRouteTv, 1000}, {kRouteDrc, 2000}};
    for (const auto &c : cases) {
        audio_set_routing(c.route);
        fold_down(output, mixed);
        assert(mixed[0] == c.left && mixed[kOutputSamples * 2 - 2] == c.left);
    }
    audio_set_routing(kRouteBoth);
}

// A sound that both devices play is as loud as on one of them, up to full scale (#294).
void test_mirrored_routing() {
    OutputBus output[kDevices] = {};
    auto expect_same = [&] {
        int16_t mixed[3][kOutputSamples * 2];
        for (int route : {kRouteBoth, kRouteTv, kRouteDrc}) {
            audio_set_routing(route);
            fold_down(output, mixed[route]);
        }
        audio_set_routing(kRouteBoth);
        for (int n = 0; n < kOutputSamples; n++) {
            for (int ch = 0; ch < 2; ch++) {
                const int16_t expected = int16_t(output[kTv][ch][n]);
                for (const auto &samples : mixed) assert(samples[n * 2 + ch] == expected);
            }
        }
    };
    for (float level : {27734.0f, 32767.0f, -32768.0f}) {
        for (int d = 0; d < kDevices; d++)
            for (int n = 0; n < kOutputSamples; n++) {
                output[d][0][n] = level;
                output[d][1][n] = -level / 2;
            }
        expect_same();
    }
    // Two periods per frame, with the right channel a quarter period ahead.
    for (int n = 0; n < kOutputSamples; n++) {
        const float phase = 4 * float(M_PI) * n / kOutputSamples;
        for (int d = 0; d < kDevices; d++) {
            output[d][0][n] = 30000 * std::sin(phase);
            output[d][1][n] = 30000 * std::cos(phase);
        }
    }
    expect_same();
}

// A name picks the playback device whose name contains it, in any case; anything else is the default.
void test_output_device() {
    assert(SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy"));
    assert(SDL_InitSubSystem(SDL_INIT_AUDIO));
    int count = 0;
    SDL_AudioDeviceID *devices = SDL_GetAudioPlaybackDevices(&count);
    assert(devices && count >= 1);
    std::string name = SDL_GetAudioDeviceName(devices[0]);
    assert(name.size() > 4);
    std::string part = name.substr(1, 4);
    for (char &letter : part) letter = char(std::toupper((unsigned char)letter));
    assert(output_device("") == SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK);
    assert(output_device(part) == devices[0]);
    assert(output_device("no such device") == SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK);
    SDL_free(devices);
    setenv("RECOMP_AUDIO_OUTPUT", "no such device", 1);
    auto stream = Output::open();
    assert(stream && stream->own);
    unsetenv("RECOMP_AUDIO_OUTPUT");
    stream.reset();
    for (int session = 0; session < 2; ++session) {
        audio_prepare_output(part.c_str());
        assert(g_prepared_output);
        auto first = Output::open();
        auto second = Output::open();
        assert(first && second && first->own != second->own);
        assert(g_prepared_output);
        first.reset();
        second.reset();
        audio_release_output();
        assert(!g_prepared_output);
    }
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
}

// The host keeps the app callbacks and a copy of the transition audio, so both are bounded.
void test_guest_sizes(uint8_t *memory) {
    Process process;
    process.mem = memory;
    Ax ax;
    ax.started = true;
    process.locals[0] = &ax;
    ProcessScope scope(&process);
    for (uint32_t n = 0; n < 64; n++) assert(call(impl_AXRegisterAppFrameCallback, {0x1000 + 4 * n}) == 0);
    assert(call(impl_AXRegisterAppFrameCallback, {0x2000}) == uint32_t(-1) && ax.frame_callbacks.size() == 64);
    assert(call(impl_AXDeregisterAppFrameCallback, {0x1000}) == 0);
    assert(call(impl_AXRegisterAppFrameCallback, {0x2000}) == 0);

    uint8_t params[kTransitionParamsSize] = {};
    auto set = [&](uint32_t offset, uint32_t value) {
        for (int byte = 0; byte < 4; byte++) params[offset + byte] = (uint8_t)(value >> (24 - 8 * byte));
    };
    set(kTransitionData, 128);
    set(kTransitionDataSize, 8);
    assert(transition_samples(params).size() == 4);
    set(kTransitionData, kMemorySize - 4);
    assert(transition_samples(params).empty());
    set(kTransitionData, 128);
    set(kTransitionDataSize, 0xFFFFFFFF);
    assert(transition_samples(params).empty());
}

int main() {
    uint8_t memory[kMemorySize] = {};
    test_stream_lifetime(memory);
    ppc_mem = memory;
    test_decode();
    test_device_output();
    test_frame_order();
    memset(memory, 0, sizeof memory);
    test_48k_renderer(memory);
    test_src_ratio(memory);
    test_drcvs_mode(memory);
    test_device_mix(memory);
    test_voice_steal(memory);
    test_stolen_voice_is_silent(memory);
    test_stolen_voice_reset_by_quit(memory);
    test_adpcm_overflow(memory);
    test_voice_offsets_before_data(memory);
    test_voice_offsets_wrap();
    test_src_block(memory);
    test_guest_sizes(memory);
    test_resampler(memory);
    test_filters(memory);
    test_upsampler();
    test_latency();
    test_routing();
    test_mirrored_routing();
    test_output_device();
    memset(memory, 0, sizeof memory);
    ppc_mem = memory;
    Ax ax;
    ax.callback_data = 16;
    ax.bus_pointers[kTv] = 32;
    ax.aux[kTv][1] = AuxCallback{0x1000, 0x2000, 0.5f};
    update_callback_mask(ax);
    Bus buses[kDevices][kBuses] = {};
    OutputBus output[kDevices] = {};
    for (int channel = 0; channel < 6; channel++) {
        uint32_t buffer = 128 + 576 * channel;
        ax.bus_samples[kTv][channel] = buffer;
        st32(ax.bus_pointers[kTv] + 4 * channel, buffer);
        st32(buffer + 4 * 96, 0x12345678);
        for (int sample = 0; sample < 96; sample++) {
            buses[kTv][0][channel][sample] = 50;
            buses[kTv][1][channel][sample] = 1000;
            buses[kTv][2][channel][sample] = -100 - 10 * channel - sample;
        }
    }
    PPCContext c{};
    AuxRms rms;
    ax.aux[kTv][1].return_volume = 0;
    run_effects(ax, &c, buses, output, nullptr, kFrameSamples);
    ax.aux[kTv][1].return_volume = 0.5f;
    run_effects(ax, &c, buses, output, &rms, kFrameSamples);
    assert(rms.samples == 6 * 96);
    assert(rms.changed_squares > rms.returned_squares);
    for (int channel = 0; channel < 6; channel++) {
        for (int sample = 0; sample < 96; sample++)
            assert(buses[kTv][0][channel][sample] == 50 + (200 + 20 * channel + sample) * 0.5f);
        assert(output[kTv][channel][142] == buses[kTv][0][channel][94]);
    }
    puts("audio_test: ok");
}
