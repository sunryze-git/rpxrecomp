// snd_core (AX): voices are decoded, resampled, filtered and mixed here, and played through SDL.
//
// Every 3 ms audio frame: the program's frame callbacks run, then each running voice produces a frame
// at the renderer's rate, 96 samples at 32 kHz or 144 at 48 kHz, that is added to the main and
// auxiliary buses of the TV and the GamePad, and the program's auxiliary (effect) callbacks process
// those buses. The 32 kHz renderer's main buses are then upsampled to the 48 kHz output rate, as the
// console does, for the final-mix callbacks, and the two devices are folded down to one stereo stream.
#include "kernel.h"
#include "runtime.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

static std::atomic<float> g_master_volume{1.0f};

static std::atomic<float> g_device_volume[2] = {1.0f, 1.0f};

void audio_set_volume(float volume) { g_master_volume = std::clamp(volume, 0.0f, 1.0f); }
void audio_set_device_volume(int device, float volume) {
    if (device == 0 || device == 1) g_device_volume[device] = std::clamp(volume, 0.0f, 1.0f);
}

namespace {

// A choice the interface changes while audio plays. Its environment variable, when it names one of the
// options, wins.
class Choice {
public:
    Choice(const char *env, std::vector<std::string_view> names, int fallback)
        : count(int(names.size())), value(fallback) {
        const char *text = getenv(env);
        if (!text) return;
        const auto found = std::find(names.begin(), names.end(), text);
        if (found != names.end()) {
            value = int(found - names.begin());
            forced = true;
        } else {
            std::string options;
            for (std::string_view name : names) options += (options.empty() ? "" : ", ") + std::string(name);
            log_line("%s=%s ignored: use %s", env, text, options.c_str());
        }
    }
    void set(int choice) {
        if (!forced) value = std::clamp(choice, 0, count - 1);
    }
    int get() const { return value; }

private:
    const int count;
    std::atomic<int> value;
    bool forced = false;
};

// RECOMP_AUDIO_LATENCY: how much audio waits in the output queue. Normal by default.
Choice &latency() {
    static Choice choice("RECOMP_AUDIO_LATENCY", {"low", "normal", "high"}, 1);
    return choice;
}
// RECOMP_AUDIO_RESAMPLER: "console", "linear" or "cubic", used only until a voice selects its own SRC type.
Choice &resampler() {
    static Choice choice("RECOMP_AUDIO_RESAMPLER", {"console", "linear", "cubic"}, 0);
    return choice;
}
// RECOMP_AUDIO_DEVICE: "tv" or "drc" to hear one device; by default both are averaged.
enum Routing { kRouteBoth, kRouteTv, kRouteDrc };
Choice &routing() {
    static Choice choice("RECOMP_AUDIO_DEVICE", {"both", "tv", "drc"}, kRouteBoth);
    return choice;
}

} // namespace

void audio_set_latency(int level) { latency().set(level); }
void audio_set_resampler(int mode) { resampler().set(mode); }
void audio_set_routing(int device) { routing().set(device); }

namespace {

constexpr uint32_t kVoiceCount = 96, kVoiceStructSize = 0x100;
static_assert(kVoiceStructSize == 0x100);
constexpr float kMaxGain = 65535.0f / 32768.0f;
// The 32 kHz renderer's frame; the 48 kHz renderer's is the output frame.
constexpr int kFrameSamples = 96;
constexpr int kOutputRate = 48000, kOutputSamples = 144;
// AXInitParams.renderer (wut AX_INIT_RENDERER).
constexpr uint32_t kRenderer32k = 0, kRenderer48k = 1;
constexpr uint16_t kFormatAdpcm = 0, kFormatPcm16 = 0x0A, kFormatPcm8 = 0x19;
constexpr uint32_t kVoiceTypeStream = 1;
constexpr float kUnity = 32768.0f;
constexpr int kDevices = 2, kTv = 0, kBuses = 4, kAuxBuses = 3, kMaxChannels = 6;
constexpr int kChannels[kDevices] = {6, 4};

// A gain that moves by `delta` every sample, as the hardware's volume registers do.
struct Ramp {
    float value = 0.0f, delta = 0.0f;
    float step() {
        float current = value;
        value = std::clamp(value + delta, 0.0f, 65535.0f / kUnity);
        return current;
    }
    bool silent() const { return value == 0.0f && delta == 0.0f; }
};

Ramp read_ramp(uint32_t addr) { return Ramp{ld16(addr) / kUnity, (int16_t)ld16(addr + 2) / kUnity}; }

struct Voice {
    uint32_t addr = 0;
    bool acquired = false, running = false;
    // dropping: taken from its owner, whose callbacks are running.
    bool dropping = false;
    // The owner's callbacks and the context the Ex callback receives. order: when the voice was
    // last put at its priority; the oldest of the lowest priority is taken first.
    uint32_t priority = 0, callback = 0, callback_ex = 0, context = 0;
    uint64_t order = 0;

    uint16_t format = kFormatPcm16;
    bool loop = false, streaming = false;
    // Offsets count samples, or nibbles for ADPCM, from `data`. The end offset is the last valid one.
    uint32_t loop_offset = 0, end_offset = 0, current = 0, data = 0, loop_count = 0;
    uint32_t ratio = 0x10000;
    uint16_t fraction = 0;
    int src_type = -1;                    // No AXSetVoiceSrcType yet.
    std::array<int16_t, 4> src_history{}; // Oldest first.

    int16_t coefficients[16] = {};
    uint16_t pred_scale = 0, loop_pred_scale = 0;
    int16_t history[2] = {}, loop_history[2] = {};
    bool loop_state_set = false;

    Ramp volume{1.0f, 0.0f};
    // Per device, channel and bus (0 is the main bus, 1 to 3 the auxiliary ones).
    Ramp mix[kDevices][kMaxChannels][kBuses];
    uint64_t active_mix_mask = 0;
    bool mix_mask_valid = false;

    bool lowpass = false, biquad = false;
    float lowpass_a = 1.0f, lowpass_b = 0.0f;
    float biquad_b[3] = {1.0f, 0.0f, 0.0f}, biquad_a[2] = {};
    int16_t lowpass_state = 0, biquad_x[2] = {}, biquad_y[2] = {};
};

struct AuxCallback {
    uint32_t function = 0, context = 0;
    float return_volume = 1.0f;
};

struct AuxRms {
    double returned_squares = 0.0, changed_squares = 0.0;
    unsigned samples = 0;
};

std::mutex g_audio_lock;
// Written by the foreground process only.
FILE *g_dump;

// A process's voices and callbacks, under g_audio_lock.
struct Ax;
std::mutex g_ax_list_lock;
std::vector<Ax *> g_ax_list;
std::atomic<bool> g_audio_paused{false};
// Keep the selected device open across AXQuit and foreground switches.
// Each mixer and transition sound still has its own SDL queue.
SDL_AudioDeviceID g_prepared_output;

// A paused SDL stream receives each guest's mixed sound directly.
struct Output {
    std::unique_ptr<SDL_AudioStream, decltype(&SDL_DestroyAudioStream)> own{nullptr, SDL_DestroyAudioStream};

    Output() = default;
    // Paused. Null without audio.
    static std::unique_ptr<Output> open();
    Output(const Output &) = delete;
    Output &operator=(const Output &) = delete;
    // The device's period, or 0 if unknown.
    int period_ms() const;
    void put(const int16_t *samples, int bytes) { SDL_PutAudioStreamData(own.get(), samples, bytes); }
    // In bytes, or negative if unknown.
    int queued() const { return SDL_GetAudioStreamQueued(own.get()); }
    bool play() { return SDL_ResumeAudioStreamDevice(own.get()); }
    void pause() { SDL_PauseAudioStreamDevice(own.get()); }
    void clear() { SDL_ClearAudioStream(own.get()); }
};

struct Ax {
    Ax() {
        std::lock_guard lock(g_ax_list_lock);
        g_ax_list.push_back(this);
    }
    ~Ax() {
        std::lock_guard lock(g_ax_list_lock);
        std::erase(g_ax_list, this);
    }
    // started: the voices and audio thread exist. initialized: between AXInit and AXQuit, which the HOME
    // Menu checks before its own AXInit each time it takes the foreground (hbm 0x02140748).
    bool started = false, initialized = false;
    uint32_t voice_block = 0;
    std::atomic<uint32_t> default_mixer = 0;
    std::atomic<uint32_t> drc_vs_mode = 0;
    // Samples per frame of the renderer the last AXInit chose; the audio thread reads it once a frame.
    std::atomic<int> frame_samples = kFrameSamples;
    // Bitmask of registered callbacks: bits 0..5 aux[d][a], bits 6..7 final_mix[d], bit 8 frame callbacks.
    std::atomic<uint32_t> callback_mask{0};
    Voice voices[kVoiceCount];
    uint64_t next_order = 0;
    std::vector<uint32_t> frame_callbacks;
    // snd_core's single frame callback (AXRegisterFrameCallback), run with the app callbacks.
    uint32_t frame_callback = 0;
    uint32_t post_mix = 0, exceed = 0;
    uint32_t post_pointers = 0, silent_channels = 0;
    std::atomic<uint32_t> upsample_stage[kDevices]{};
    uint32_t dma[kDevices]{};
    uint32_t mixed_voices = 0;
    // TV, two GamePads and four remotes. Only TV and the first GamePad are mixed.
    AuxCallback aux[7][kAuxBuses];
    uint32_t final_mix[kDevices] = {};
    // Guest memory the bus samples are placed in for the program's callbacks: per device, the
    // channel buffers (32-bit samples), the array of pointers to them, and the callback argument.
    uint32_t bus_samples[kDevices][kMaxChannels] = {}, bus_pointers[kDevices] = {}, callback_data = 0;
    // Each main bus channel's last sample of the previous frame, for upsampling.
    float last[kDevices][kMaxChannels] = {};
    // A process that gave up the foreground is not heard.
    std::atomic<bool> background = false;
    // Each process has its own stream; the host device mixes them.
    std::mutex stream_lock;
    std::unique_ptr<Output> stream;
    bool playing = false, reopen = false;
};
ProcessLocal<Ax> g_ax;

kernel::HostDriverRegistration g_driver({
    "AX",
    [] { g_ax->background = false; },
    [] { g_ax->background = true; },
});

constexpr uint32_t kFrameCallbackBit = 1u << (kDevices * kAuxBuses + kDevices);

void update_callback_mask(Ax &ax) {
    uint32_t mask = 0;
    for (int d = 0; d < kDevices; d++) {
        for (int a = 0; a < kAuxBuses; a++)
            if (ax.aux[d][a].function) mask |= 1u << (d * kAuxBuses + a);
        if (ax.final_mix[d]) mask |= 1u << (kDevices * kAuxBuses + d);
    }
    if (ax.frame_callback || !ax.frame_callbacks.empty() || ax.exceed) mask |= kFrameCallbackBit;
    if (ax.post_mix) mask |= kFrameCallbackBit << 1;
    ax.callback_mask.store(mask, std::memory_order_release);
}

Voice *voice_at(uint32_t addr) {
    if (!addr) return nullptr;
    Ax &ax = *g_ax;
    uint32_t offset = addr - ax.voice_block;
    if (offset < kVoiceCount * kVoiceStructSize && (offset & (kVoiceStructSize - 1)) == 0) {
        Voice &voice = ax.voices[offset >> 8];
        if (voice.addr == addr) return &voice;
    }
    return nullptr;
}

void set_running(Voice &voice, bool running) {
    voice.running = running;
    st32(voice.addr + 4, running);
}

// How many offset units one byte of sample data holds.
double units_per_byte(uint16_t format) { return format == kFormatAdpcm ? 2.0 : format == kFormatPcm16 ? 0.5 : 1.0; }

// The *Ex calls give offsets from a caller-chosen base instead of the voice's data pointer.
int64_t base_shift(const Voice &voice, uint32_t samples) {
    if (!samples || !voice.data) return 0;
    return (int64_t)(((int64_t)samples - (int64_t)voice.data) * units_per_byte(voice.format));
}

int sample_rate(int frame_samples) { return frame_samples * kOutputRate / kOutputSamples; }

inline int16_t read_be16(const uint8_t *p) {
    uint16_t v;
    memcpy(&v, p, sizeof v);
    return (int16_t)__builtin_bswap16(v);
}

// AX PPC SRC coefficients (sndcore2 0x10009890, snd_core 0x1000a230).
// Phase 127-p reverses the taps of phase p.
constexpr auto kSrcBanks = [] {
    using Taps = std::array<int16_t, 4>;
    std::array<std::array<Taps, 128>, 3> banks{};
    constexpr Taps first_half[3][64] = {
        {
            {6600, 19426, 6722, 3},     {6479, 19424, 6845, 9},     {6359, 19419, 6968, 15},
            {6239, 19412, 7093, 22},    {6121, 19403, 7219, 28},    {6004, 19391, 7345, 34},
            {5888, 19377, 7472, 41},    {5773, 19361, 7600, 48},    {5659, 19342, 7728, 55},
            {5546, 19321, 7857, 62},    {5434, 19298, 7987, 69},    {5323, 19273, 8118, 77},
            {5213, 19245, 8249, 84},    {5104, 19215, 8381, 92},    {4997, 19183, 8513, 101},
            {4890, 19148, 8646, 109},   {4785, 19112, 8780, 118},   {4681, 19073, 8914, 127},
            {4579, 19031, 9048, 137},   {4477, 18988, 9183, 147},   {4377, 18942, 9318, 157},
            {4277, 18895, 9454, 168},   {4179, 18845, 9590, 179},   {4083, 18793, 9726, 190},
            {3987, 18738, 9863, 202},   {3893, 18682, 10000, 215},  {3800, 18624, 10137, 228},
            {3709, 18563, 10274, 241},  {3618, 18500, 10411, 255},  {3529, 18436, 10549, 270},
            {3441, 18369, 10687, 285},  {3355, 18300, 10824, 300},  {3269, 18230, 10962, 317},
            {3186, 18157, 11100, 334},  {3103, 18082, 11238, 351},  {3022, 18006, 11375, 369},
            {2942, 17927, 11513, 388},  {2863, 17847, 11650, 408},  {2785, 17765, 11788, 428},
            {2709, 17681, 11925, 449},  {2635, 17595, 12062, 471},  {2561, 17507, 12198, 494},
            {2489, 17418, 12334, 517},  {2418, 17327, 12470, 541},  {2348, 17234, 12606, 566},
            {2280, 17140, 12741, 592},  {2213, 17044, 12876, 619},  {2147, 16946, 13010, 647},
            {2083, 16846, 13144, 675},  {2020, 16745, 13277, 704},  {1958, 16643, 13409, 735},
            {1897, 16539, 13541, 766},  {1838, 16434, 13673, 798},  {1780, 16327, 13803, 832},
            {1723, 16218, 13933, 866},  {1667, 16109, 14062, 901},  {1613, 15998, 14191, 937},
            {1560, 15885, 14318, 975},  {1508, 15772, 14445, 1013}, {1457, 15657, 14571, 1052},
            {1407, 15540, 14695, 1093}, {1359, 15423, 14819, 1134}, {1312, 15304, 14942, 1177},
            {1266, 15185, 15064, 1221},
        },
        {
            {3195, 26287, 3329, -32},   {3064, 26281, 3467, -34},   {2936, 26270, 3608, -38},
            {2811, 26253, 3751, -42},   {2688, 26230, 3897, -46},   {2568, 26202, 4046, -50},
            {2451, 26169, 4199, -54},   {2338, 26130, 4354, -58},   {2227, 26085, 4512, -63},
            {2120, 26035, 4673, -67},   {2015, 25980, 4837, -72},   {1912, 25919, 5004, -76},
            {1813, 25852, 5174, -81},   {1716, 25780, 5347, -87},   {1622, 25704, 5522, -92},
            {1531, 25621, 5701, -98},   {1442, 25533, 5882, -103},  {1357, 25440, 6066, -109},
            {1274, 25342, 6253, -115},  {1193, 25239, 6442, -121},  {1115, 25131, 6635, -127},
            {1040, 25018, 6830, -133},  {967, 24899, 7027, -140},   {897, 24776, 7227, -146},
            {829, 24648, 7430, -153},   {764, 24516, 7635, -159},   {701, 24379, 7842, -166},
            {641, 24237, 8052, -174},   {583, 24091, 8264, -181},   {526, 23940, 8478, -187},
            {472, 23785, 8695, -194},   {420, 23626, 8914, -202},   {371, 23462, 9135, -209},
            {324, 23295, 9358, -215},   {279, 23123, 9583, -222},   {236, 22948, 9809, -230},
            {194, 22769, 10038, -237},  {154, 22586, 10269, -243},  {117, 22399, 10501, -250},
            {81, 22208, 10735, -258},   {47, 22015, 10970, -265},   {15, 21818, 11206, -271},
            {-16, 21618, 11444, -277},  {-44, 21415, 11684, -283},  {-71, 21208, 11924, -290},
            {-97, 20999, 12166, -296},  {-121, 20786, 12409, -302}, {-143, 20571, 12653, -306},
            {-163, 20354, 12898, -311}, {-183, 20134, 13143, -316}, {-201, 19911, 13389, -321},
            {-218, 19686, 13635, -325}, {-234, 19459, 13882, -328}, {-248, 19230, 14130, -332},
            {-261, 18998, 14377, -335}, {-273, 18765, 14625, -337}, {-284, 18531, 14873, -339},
            {-294, 18295, 15121, -341}, {-302, 18057, 15369, -341}, {-310, 17817, 15617, -341},
            {-317, 17577, 15864, -340}, {-323, 17335, 16111, -340}, {-328, 17092, 16357, -338},
            {-332, 16848, 16603, -336},
        },
        {
            {-68, 32639, 69, -5},         {-200, 32630, 212, -15},      {-328, 32613, 359, -26},
            {-450, 32586, 512, -36},      {-568, 32551, 669, -47},      {-680, 32507, 832, -58},
            {-788, 32454, 1000, -69},     {-891, 32393, 1174, -80},     {-990, 32323, 1352, -92},
            {-1084, 32244, 1536, -103},   {-1173, 32157, 1724, -115},   {-1258, 32061, 1919, -128},
            {-1338, 31956, 2118, -140},   {-1414, 31844, 2322, -153},   {-1486, 31723, 2532, -167},
            {-1554, 31593, 2747, -180},   {-1617, 31456, 2967, -194},   {-1676, 31310, 3192, -209},
            {-1732, 31157, 3422, -224},   {-1783, 30995, 3657, -240},   {-1830, 30826, 3897, -256},
            {-1874, 30649, 4143, -272},   {-1914, 30464, 4393, -289},   {-1951, 30272, 4648, -307},
            {-1984, 30072, 4908, -325},   {-2014, 29866, 5172, -343},   {-2040, 29652, 5442, -362},
            {-2063, 29431, 5716, -382},   {-2083, 29203, 5994, -403},   {-2100, 28968, 6277, -424},
            {-2114, 28727, 6565, -445},   {-2125, 28480, 6857, -468},   {-2133, 28226, 7153, -490},
            {-2139, 27966, 7453, -514},   {-2142, 27700, 7758, -538},   {-2142, 27428, 8066, -563},
            {-2141, 27151, 8378, -588},   {-2136, 26867, 8694, -614},   {-2130, 26579, 9013, -641},
            {-2121, 26285, 9336, -668},   {-2111, 25987, 9663, -696},   {-2098, 25683, 9993, -724},
            {-2084, 25375, 10326, -753},  {-2067, 25063, 10662, -783},  {-2049, 24746, 11000, -813},
            {-2030, 24425, 11342, -844},  {-2009, 24100, 11686, -875},  {-1986, 23771, 12033, -907},
            {-1962, 23438, 12382, -939},  {-1937, 23103, 12733, -972},  {-1911, 22764, 13086, -1005},
            {-1883, 22422, 13441, -1039}, {-1855, 22077, 13798, -1072}, {-1825, 21729, 14156, -1107},
            {-1795, 21380, 14516, -1141}, {-1764, 21027, 14877, -1176}, {-1732, 20673, 15239, -1211},
            {-1700, 20317, 15602, -1246}, {-1667, 19959, 15965, -1282}, {-1633, 19600, 16329, -1317},
            {-1599, 19239, 16694, -1353}, {-1564, 18878, 17058, -1388}, {-1530, 18515, 17423, -1424},
            {-1495, 18151, 17787, -1459},
        },
    };
    for (int b = 0; b < 3; ++b) {
        for (int p = 0; p < 64; ++p) {
            banks[b][p] = first_half[b][p];
            std::reverse_copy(first_half[b][p].begin(), first_half[b][p].end(), banks[b][127 - p].begin());
        }
    }
    return banks;
}();

enum class Resampler { Copy, Linear, FourTap, Cubic };

// Catmull-Rom between the middle two of four samples. It passes through them, so a voice played at its
// own rate is only delayed.
inline float cubic(float a, float b, float c, float d, float t) {
    return b + 0.5f * t * (c - a + t * (2 * a - 5 * b + 4 * c - d + t * (3 * (b - c) + d - a)));
}

// Decode and resample up to one frame, stopping at the end of a non-looping voice.
template<uint16_t Format, Resampler Mode>
int render_samples(Voice &voice, float *out, int samples) {
    // The offsets are the guest's: every address wraps within guest memory.
    const uint8_t *const memory = MEM(0);
    const uint32_t data = voice.data;
    auto sample_data = [&](int64_t offset) { return memory + uint32_t(data + offset); };
    const bool loop = voice.loop;
    const bool streaming = voice.streaming;
    const bool streaming_loop = streaming && loop;
    // An *Ex call can point into a stream buffer before voice.data.
    const int32_t loop_offset = voice.loop_offset;
    const int32_t end_offset = voice.end_offset;
    int64_t current = int32_t(voice.current);
    uint16_t fraction = voice.fraction;
    auto h = voice.src_history;
    uint32_t loop_count = voice.loop_count;

    uint16_t pred_scale = voice.pred_scale;
    int16_t hist0 = voice.history[0], hist1 = voice.history[1];
    int32_t adpcm_scale = 0, adpcm_c0 = 0, adpcm_c1 = 0;
    auto update_adpcm_header = [&] {
        uint32_t idx = (pred_scale >> 4) & 7;
        adpcm_scale = 1 << (pred_scale & 15);
        adpcm_c0 = voice.coefficients[idx * 2];
        adpcm_c1 = voice.coefficients[idx * 2 + 1];
    };
    if constexpr (Format == kFormatAdpcm) update_adpcm_header();

    auto do_loop = [&] {
        current = loop_offset;
        loop_count++;
        if constexpr (Format == kFormatAdpcm) {
            if (voice.loop_state_set) {
                pred_scale = voice.loop_pred_scale;
                update_adpcm_header();
                if (!streaming) {
                    hist0 = voice.loop_history[0];
                    hist1 = voice.loop_history[1];
                }
            }
        }
    };

    int count = 0;
    for (; count < samples; count++) {
        const uint64_t phase = Mode == Resampler::Copy ? 0x10000 : uint64_t(fraction) + voice.ratio;
        for (uint32_t n = phase >> 16; n; --n) {
            if (!streaming_loop && current > end_offset) {
                if (!loop) {
                    set_running(voice, false);
                    goto finished;
                }
                do_loop();
            }
            int32_t sample;
            if constexpr (Format == kFormatPcm16) {
                sample = read_be16(sample_data(current * 2));
            } else if constexpr (Format == kFormatPcm8) {
                sample = (int8_t)*sample_data(current) << 8;
            } else {
                if ((current & 15) == 0) {
                    pred_scale = *sample_data(current >> 1);
                    update_adpcm_header();
                    current += 2;
                }
                uint8_t byte = *sample_data(current >> 1);
                int32_t nibble = (current & 1) ? (byte & 15) : (byte >> 4);
                if (nibble >= 8) nibble -= 16;
                int64_t sum =
                    (int64_t)nibble * adpcm_scale * 2048 + 1024 + (int64_t)adpcm_c0 * hist0 + (int64_t)adpcm_c1 * hist1;
                sample = (int32_t)std::clamp<int64_t>(sum >> 11, -32768, 32767);
                hist1 = hist0;
                hist0 = (int16_t)sample;
            }
            if (streaming_loop && current == end_offset) {
                do_loop();
            } else {
                current++;
            }
            if constexpr (Mode == Resampler::Copy) out[count] = float(sample);
            else h = {h[1], h[2], h[3], int16_t(sample)};
        }
        if constexpr (Mode != Resampler::Copy) fraction = uint16_t(phase);
        if constexpr (Mode == Resampler::FourTap) {
            const auto &taps = kSrcBanks[voice.src_type < 0 ? 0 : voice.src_type - 2][fraction >> 9];
            int sum = 0;
            // Division truncates each signed product toward zero. AX uses eight extra fractional bits.
            for (int i = 0; i < 4; ++i) sum += h[i] * taps[i] / 128;
            out[count] = std::clamp(sum, -0x800000, 0x7fff00) / 256.0f;
        } else if constexpr (Mode == Resampler::Linear) {
            int left = (h[0] * (65536 - fraction)) >> 7;
            int right = (h[1] * fraction) >> 7;
            out[count] = ((left + right) >> 1) / 256.0f;
        } else if constexpr (Mode == Resampler::Cubic) {
            out[count] = cubic(h[0], h[1], h[2], h[3], fraction / 65536.0f);
        }
    }

finished:
    voice.current = current;
    voice.fraction = fraction;
    voice.src_history = h;
    voice.loop_count = loop_count;
    if constexpr (Format == kFormatAdpcm) {
        voice.pred_scale = pred_scale;
        voice.history[0] = hist0;
        voice.history[1] = hist1;
    }
    return count;
}

// Explicit AX selections win. Without a host preference, new voices use four taps (bank 0).
template<uint16_t Format>
int render_format(Voice &voice, float *out, int samples) {
    if (voice.src_type == 0) return render_samples<Format, Resampler::Copy>(voice, out, samples);
    int setting = voice.src_type < 0 ? resampler().get() : 0;
    if (voice.src_type == 1 || setting == 1) return render_samples<Format, Resampler::Linear>(voice, out, samples);
    if (setting == 2) return render_samples<Format, Resampler::Cubic>(voice, out, samples);
    return render_samples<Format, Resampler::FourTap>(voice, out, samples);
}

int render(Voice &voice, float *out, int samples) {
    int count;
    if (voice.format == kFormatPcm16) count = render_format<kFormatPcm16>(voice, out, samples);
    else if (voice.format == kFormatPcm8) count = render_format<kFormatPcm8>(voice, out, samples);
    else count = render_format<kFormatAdpcm>(voice, out, samples);
    if (count == 0) return 0;

    if (voice.volume.delta == 0.0f) {
        const float v = voice.volume.value;
        if (v != 1.0f) {
            for (int i = 0; i < count; i++) out[i] *= v;
        }
    } else {
        const float v = voice.volume.value, d = voice.volume.delta;
        const float end = v + d * (float)count;
        if (v >= 0.0f && v <= kMaxGain && end >= 0.0f && end <= kMaxGain) {
            for (int i = 0; i < count; i++) out[i] *= v + d * (float)i;
            voice.volume.value = std::clamp(end, 0.0f, kMaxGain);
        } else {
            for (int i = 0; i < count; i++) out[i] *= voice.volume.step();
        }
    }
    // The PPC renderer (sndcore2 0x020074e0) filters the envelope output. Only
    // the delay registers are quantized, so the next stage sees the full result.
    auto state = [](float x) { return int16_t(std::clamp(x, -32768.0f, 32767.0f)); };
    if (voice.biquad) {
        auto &x = voice.biquad_x;
        auto &y = voice.biquad_y;
        const auto &b = voice.biquad_b;
        const auto &a = voice.biquad_a;
        for (int i = 0; i < count; ++i) {
            float r = b[0] * out[i];
            r = std::fma(b[1], float(x[0]), r);
            r = std::fma(b[2], float(x[1]), r);
            r = std::fma(a[0], float(y[0]), r);
            r = std::fma(a[1], float(y[1]), r);
            x[1] = x[0];
            x[0] = state(out[i]);
            y[1] = y[0];
            y[0] = state(r);
            out[i] = r;
        }
    }
    if (voice.lowpass) {
        for (int i = 0; i < count; ++i) {
            out[i] = std::fma(voice.lowpass_a, out[i], voice.lowpass_b * voice.lowpass_state);
            voice.lowpass_state = state(out[i]);
        }
    }
    return count;
}

// Room for a frame of either renderer.
using Bus = float[kMaxChannels][kOutputSamples];
using OutputBus = float[kMaxChannels][kOutputSamples];

void rebuild_mix_mask(Voice &voice) {
    uint64_t mask = 0;
    for (int device = 0; device < kDevices; device++)
        for (int channel = 0; channel < kChannels[device]; channel++)
            for (int bus = 0; bus < kBuses; bus++)
                if (!voice.mix[device][channel][bus].silent())
                    mask |= 1ull << ((device * kMaxChannels + channel) * kBuses + bus);
    voice.active_mix_mask = mask;
    voice.mix_mask_valid = true;
}

void mix_voices(Ax &ax, Bus buses[kDevices][kBuses], int frame_samples, uint8_t *dirty_buses = nullptr) {
    std::lock_guard lock(g_audio_lock);
    uint8_t dirty = dirty_buses ? *dirty_buses : 0;
    ax.mixed_voices = 0;
    for (Voice &voice : ax.voices) {
        if (!voice.acquired || !voice.running || !voice.data) continue;
        float samples[kOutputSamples];
        int count = render(voice, samples, frame_samples);
        if (!count) continue;
        ++ax.mixed_voices;
        if (!voice.mix_mask_valid) rebuild_mix_mask(voice);
        uint64_t mask = voice.active_mix_mask;
        while (mask) {
            int bit = std::countr_zero(mask);
            mask &= mask - 1;
            int bus = bit & 3;
            int dc = bit >> 2;
            int device = dc >= kMaxChannels ? 1 : 0;
            int channel = device ? dc - kMaxChannels : dc;
            Ramp &gain = voice.mix[device][channel][bus];
            if (gain.silent()) continue;
            dirty |= 1u << (device * kBuses + bus);
            float *out = buses[device][bus][channel];
            if (gain.delta == 0.0f) {
                const float g = gain.value;
                for (int n = 0; n < count; n++) out[n] += samples[n] * g;
            } else {
                const float v = gain.value, d = gain.delta;
                const float end = v + d * (float)count;
                if (v >= 0.0f && v <= kMaxGain && end >= 0.0f && end <= kMaxGain) {
                    for (int n = 0; n < count; n++) out[n] += samples[n] * (v + d * (float)n);
                    gain.value = std::clamp(end, 0.0f, kMaxGain);
                } else {
                    for (int n = 0; n < count; n++) out[n] += samples[n] * gain.step();
                }
            }
        }
    }
    if (dirty_buses) *dirty_buses = dirty;
}

// Hands one bus to a guest callback as 32-bit samples and takes back what the callback left.
void to_guest(const Ax &ax, int device, const Bus &bus, int samples) {
    // Aux and final-mix callbacks share a writable guest pointer table.
    for (int channel = 0; channel < kChannels[device]; channel++) {
        st32(ax.bus_pointers[device] + 4 * channel, ax.bus_samples[device][channel]);
        for (int n = 0; n < samples; n++)
            st32(ax.bus_samples[device][channel] + 4 * n, (uint32_t)(int32_t)std::lround(bus[channel][n]));
    }
}

void from_guest(const Ax &ax, int device, Bus &bus, int samples) {
    for (int channel = 0; channel < kChannels[device]; channel++)
        for (int n = 0; n < samples; n++)
            bus[channel][n] = (float)(int32_t)ld32(ax.bus_samples[device][channel] + 4 * n);
}

// sndcore2 0x02007b2c. Before final mix AX carries eight fractional bits. After
// the callback it takes integer samples. Keep the previous sample in bus units.
void upsample(Ax &ax, int device, const Bus &in, OutputBus &out, bool late) {
    static_assert(kFrameSamples * 3 == kOutputSamples * 2);
    constexpr float kOneThird = std::bit_cast<float>(0x3eaaaaaau), kTwoThirds = 2.0f / 3.0f;
    const float scale = late ? 1.0f : 256.0f;
    auto convert = [scale](float x) { return std::floor(std::trunc(x) / scale); };
    for (int channel = 0; channel < kChannels[device]; channel++) {
        float prev = ax.last[device][channel] * scale;
        for (int k = 0; k < kFrameSamples / 2; ++k) {
            float a = std::trunc(in[channel][2 * k] * scale);
            float b = std::trunc(in[channel][2 * k + 1] * scale);
            float q = a * kOneThird;
            out[channel][3 * k] = convert(std::fma(prev, kTwoThirds, q));
            out[channel][3 * k + 1] = convert(a);
            out[channel][3 * k + 2] = convert(std::fma(b, kTwoThirds, q));
            prev = b;
        }
        ax.last[device][channel] = prev / scale;
    }
}

// The main bus at the output rate: the 48 kHz renderer's as it is.
void to_output(Ax &ax, int device, const Bus &in, OutputBus &out, int frame_samples) {
    if (frame_samples != kOutputSamples) return upsample(ax, device, in, out, false);
    for (int channel = 0; channel < kChannels[device]; channel++) {
        memcpy(out[channel], in[channel], sizeof out[channel]);
        ax.last[device][channel] = in[channel][kOutputSamples - 1];
    }
}

void run_effects(Ax &ax, PPCContext *c, Bus buses[kDevices][kBuses], OutputBus output[kDevices], AuxRms *rms,
                 int frame_samples, uint8_t *dirty_buses = nullptr) {
    const uint32_t cb_mask = ax.callback_mask.load(std::memory_order_acquire);
    for (int device = 0; device < kDevices; device++) {
        for (int aux = 0; aux < kAuxBuses; aux++) {
            if (!(cb_mask & (1u << (device * kAuxBuses + aux)))) continue;
            AuxCallback callback;
            {
                std::lock_guard lock(g_audio_lock);
                callback = ax.aux[device][aux];
            }
            if (!callback.function) continue;
            const Bus &bus = buses[device][1 + aux];
            to_guest(ax, device, bus, frame_samples);
            // The aux callback receives channel pointers, context, then two u32 counts.
            st32(ax.callback_data, kChannels[device]);
            st32(ax.callback_data + 4, frame_samples);
            guest_call(c, callback.function, ax.bus_pointers[device], callback.context, ax.callback_data);
            if (dirty_buses) *dirty_buses |= 1u << (device * kBuses + 0);
            for (int channel = 0; channel < kChannels[device]; channel++) {
                for (int n = 0; n < frame_samples; n++) {
                    float sample = (float)(int32_t)ld32(ax.bus_samples[device][channel] + 4 * n);
                    float returned = sample * callback.return_volume;
                    buses[device][0][channel][n] += returned;
                    if (rms) {
                        double changed = (sample - std::round(bus[channel][n])) * callback.return_volume;
                        rms->returned_squares += (double)returned * returned;
                        rms->changed_squares += changed * changed;
                        rms->samples++;
                    }
                }
            }
        }
        uint32_t final_mix = 0;
        if (cb_mask & (1u << (kDevices * kAuxBuses + device))) {
            std::lock_guard lock(g_audio_lock);
            final_mix = ax.final_mix[device];
        }
        bool late = final_mix && ax.upsample_stage[device] != 0 && frame_samples != kOutputSamples;
        if (!late) to_output(ax, device, buses[device][0], output[device], frame_samples);
        if (!final_mix) continue;
        Bus &bus = late ? buses[device][0] : output[device];
        int count = late ? frame_samples : kOutputSamples;
        to_guest(ax, device, bus, count);
        // Argument: pointer to the channel pointers, channels, samples, devices, output channels.
        st32(ax.callback_data, ax.bus_pointers[device]);
        st16(ax.callback_data + 4, kChannels[device]);
        st16(ax.callback_data + 6, count);
        st16(ax.callback_data + 8, 1);
        st16(ax.callback_data + 10, kChannels[device]);
        guest_call(c, final_mix, ax.callback_data);
        from_guest(ax, device, bus, count);
        if (late) {
            if (dirty_buses) *dirty_buses |= 1u << (device * kBuses);
            upsample(ax, device, bus, output[device], true);
        }
    }
    if (cb_mask & (kFrameCallbackBit << 1)) {
        uint32_t callback;
        {
            std::lock_guard lock(g_audio_lock);
            callback = ax.post_mix;
        }
        if (!callback) return;
        uint32_t slot = ax.post_pointers;
        for (int d = 0; d < kDevices; ++d) {
            to_guest(ax, d, output[d], kOutputSamples);
            for (int ch = 0; ch < kChannels[d]; ++ch, slot += 4) st32(slot, ax.bus_samples[d][ch]);
        }
        // The second GamePad occupies the last four channels.
        memset(MEM(ax.silent_channels), 0, 4 * kOutputSamples * 4);
        for (int ch = 0; ch < 4; ++ch) st32(slot + ch * 4, ax.silent_channels + ch * kOutputSamples * 4);
        st32(ax.callback_data, ax.post_pointers);
        st16(ax.callback_data + 4, 14);
        st16(ax.callback_data + 6, kOutputSamples);
        guest_call(c, callback, ax.callback_data);
        for (int d = 0; d < kDevices; ++d) from_guest(ax, d, output[d], kOutputSamples);
    }
}

constexpr uint32_t kDmaBytes = kOutputSamples * 2 * sizeof(int16_t);

void publish_dma(Ax &ax, const OutputBus output[kDevices]) {
    std::lock_guard lock(g_audio_lock);
    for (int d = 0; d < kDevices; ++d)
        for (int n = 0; n < kOutputSamples; ++n)
            for (int ch = 0; ch < 2; ++ch)
                st16(ax.dma[d] + 4 * n + 2 * ch, int16_t(std::clamp(output[d][ch][n], -32768.f, 32767.f)));
}

// Folds the TV's six channels (left, right, surround left, surround right, center, subwoofer)
// and the GamePad's left and right into one stereo frame.
void fold_down(const OutputBus output[kDevices], int16_t *out) {
    constexpr float kSide = 0.7071f;
    const float tv_volume = g_device_volume[kTv], drc_volume = g_device_volume[1];
    const int route = routing().get();
    const bool play_tv = route != kRouteDrc, play_drc = route != kRouteTv;
    for (int n = 0; n < kOutputSamples; n++) {
        float left = 0.0f, right = 0.0f;
        if (play_tv) {
            const OutputBus &tv = output[kTv];
            left += tv_volume * (tv[0][n] + kSide * (tv[2][n] + tv[4][n] + tv[5][n]));
            right += tv_volume * (tv[1][n] + kSide * (tv[3][n] + tv[4][n] + tv[5][n]));
        }
        if (play_drc) {
            left += drc_volume * output[1][0][n];
            right += drc_volume * output[1][1][n];
        }
        // Titles often play the same sound on both devices, so average them to keep its level.
        float scale = play_tv && play_drc ? 0.5f : 1.0f;
        out[n * 2] = (int16_t)std::clamp(left * scale, -32768.0f, 32767.0f);
        out[n * 2 + 1] = (int16_t)std::clamp(right * scale, -32768.0f, 32767.0f);
    }
}

// Milliseconds of mixed audio to keep queued: one device read plus enough for a brief host scheduling
// stall. At each latency, a floor and the margin over a device period.
int queue_reserve_ms(int period_ms) {
    constexpr struct {
        int floor, margin;
    } kReserve[] = {{25, 20}, {50, 45}, {100, 95}};
    const auto &reserve = kReserve[latency().get()];
    return std::max(reserve.floor, reserve.margin + period_ms);
}

// Produces one frame every 3 ms, as the console does. As in snd_core, the frame callbacks (0x02005BA4)
// run before the final-mix callbacks (0x02007DBC): Pikmin 3 removes its final-mix callback in one, after
// it cleared the pointer that callback reads. A program that renders in software when a frame callback
// wakes it has until the next frame to do so. The AX thread, which snd_core creates at 0x02008EE0 with
// priority 14 on the core that called AXInit, never runs callbacks alongside that core's threads, which
// edit what they read. On the recompiled coreinit this thread is such a coreinit thread.
void audio_thread(PPCContext *c) {
    Ax &ax = *g_ax;
    const bool host_threads = !kernel::runs_coreinit();
    const bool report_aux = getenv("RECOMP_AUDIO_AUX_RMS") != nullptr;
    AuxRms aux_rms;
    int aux_frames = 0;
    Bus buses[kDevices][kBuses] = {};
    OutputBus output[kDevices] = {};
    constexpr int64_t kFrameNanos = 1000000000ll * kOutputSamples / kOutputRate;
    constexpr int64_t kMaxCatchupNanos = 4 * kFrameNanos;
    constexpr int kBytesPerMs = kOutputRate * 2 * sizeof(int16_t) / 1000;
    int period_ms = 0;
    if (std::lock_guard lock(ax.stream_lock); ax.stream) period_ms = ax.stream->period_ms();
    uint8_t dirty_buses = 0;
    std::vector<uint32_t> callbacks;
    uint64_t pause_gen = guest_pause_generation();
    timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    for (;;) {
        if (host_threads) {
            sched_enter();
            interrupts_block();
            sched_leave();
        } else if (current_process().exiting || guest_is_paused()) {
            sched_enter();
            sched_leave();
        }
        if (const uint64_t gen = guest_pause_generation(); gen != pause_gen) {
            pause_gen = gen;
            clock_gettime(CLOCK_MONOTONIC, &next);
        }
        const int frame_samples = ax.frame_samples;
        const int reserve_ms = queue_reserve_ms(period_ms);
        const int low_water = reserve_ms * kBytesPerMs;
        const int high_water = (reserve_ms + 20) * kBytesPerMs;
        if (dirty_buses) {
            for (int d = 0; d < kDevices; d++)
                for (int b = 0; b < kBuses; b++)
                    if (dirty_buses & (1u << (d * kBuses + b))) memset(buses[d][b], 0, sizeof(Bus));
            dirty_buses = 0;
        }
        if (ax.callback_mask.load(std::memory_order_acquire) & kFrameCallbackBit) {
            {
                std::lock_guard lock(g_audio_lock);
                callbacks.assign(ax.frame_callbacks.begin(), ax.frame_callbacks.end());
                if (ax.frame_callback) callbacks.push_back(ax.frame_callback);
            }
            for (uint32_t callback : callbacks) guest_call(c, callback);
        }
        mix_voices(ax, buses, frame_samples, &dirty_buses);
        bool measure_aux = report_aux && !ax.background;
        run_effects(ax, c, buses, output, measure_aux ? &aux_rms : nullptr, frame_samples, &dirty_buses);
        publish_dma(ax, output);
        if (ax.callback_mask.load(std::memory_order_acquire) & kFrameCallbackBit) {
            uint32_t exceed;
            {
                std::lock_guard lock(g_audio_lock);
                exceed = ax.exceed;
            }
            if (const uint64_t gen = guest_pause_generation(); gen != pause_gen) {
                pause_gen = gen;
                clock_gettime(CLOCK_MONOTONIC, &next);
            } else if (exceed) {
                timespec now;
                clock_gettime(CLOCK_MONOTONIC, &now);
                int64_t elapsed = (now.tv_sec - next.tv_sec) * 1000000000ll + now.tv_nsec - next.tv_nsec;
                if (elapsed >= kFrameNanos) guest_call(c, exceed, 0);
            }
        }
        if (host_threads) {
            sched_enter();
            interrupts_unblock();
            sched_leave();
        }
        if (measure_aux && ++aux_frames * kOutputSamples >= kOutputRate) {
            unsigned samples = std::max(1u, aux_rms.samples);
            log_line("AX aux %016llx: return RMS %.3f, effect delta RMS %.3f (%u samples)",
                     (unsigned long long)current_bundle().title_id, std::sqrt(aux_rms.returned_squares / samples),
                     std::sqrt(aux_rms.changed_squares / samples), aux_rms.samples);
            aux_rms = {};
            aux_frames = 0;
        }

        int16_t samples[kOutputSamples * 2];
        if (ax.background.load(std::memory_order_relaxed)) {
            memset(samples, 0, sizeof samples);
        } else {
            fold_down(output, samples);
            if (const float master = g_master_volume; master != 1.0f)
                for (int16_t &sample : samples) sample = int16_t(sample * master);
            if (g_dump) fwrite(samples, 1, sizeof samples, g_dump);
        }

        // Keep the deadline independent of mixing time and gently refill or drain the queue.
        int64_t step = kFrameNanos;
        int64_t catchup = 0;
        if (std::lock_guard lock(ax.stream_lock); Output *stream = ax.stream.get()) {
            stream->put(samples, sizeof samples);
            int queued = stream->queued();
            if (queued >= 0 && queued < low_water) {
                int64_t deficit = (low_water - queued) * 1000000ll / kBytesPerMs;
                catchup = std::min(kMaxCatchupNanos, deficit);
            }
            if (!ax.playing) {
                // The stream opens paused. Prefill it at the guest's normal cadence.
                if (queued >= low_water && !g_audio_paused.load(std::memory_order_acquire)) {
                    ax.playing = stream->play();
                    if (!ax.playing) {
                        log_line("cannot start audio playback: %s", SDL_GetError());
                        ax.stream.reset();
                    }
                }
            } else if (queued >= 0 && queued < low_water) {
                step -= kFrameNanos / 10;
            } else if (queued > high_water) {
                step += kFrameNanos / 10;
            }
        }
        timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        int64_t lateness = (now.tv_sec - next.tv_sec) * 1000000000ll + now.tv_nsec - next.tv_nsec;
        // Keep a few missed frames when playback needs them. Bound the debt so
        // a long stall cannot trigger a large burst of guest callbacks.
        if (lateness >= step) {
            next = now;
            next.tv_nsec -= std::min(lateness - step, catchup);
            if (next.tv_nsec < 0) {
                next.tv_sec--;
                next.tv_nsec += 1000000000ll;
            }
            continue;
        }
        next.tv_nsec += step;
        while (next.tv_nsec >= 1000000000) {
            next.tv_nsec -= 1000000000;
            next.tv_sec++;
        }
        // The device keeps playing while guest time is held for a compile.
        system_thread_sleep_host(c, std::chrono::nanoseconds(step - lateness));
    }
}

// The playback device whose name contains `wanted`, ignoring case, else the default.
SDL_AudioDeviceID output_device(std::string_view wanted) {
    if (wanted.empty()) return SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;
    int count = 0;
    SDL_AudioDeviceID *devices = SDL_GetAudioPlaybackDevices(&count);
    SDL_AudioDeviceID found = 0;
    for (int n = 0; devices && n < count && !found; n++) {
        const char *name = SDL_GetAudioDeviceName(devices[n]);
        const std::string_view text = name ? name : "";
        const auto match = std::search(text.begin(), text.end(), wanted.begin(), wanted.end(), [](char a, char b) {
            return std::tolower((unsigned char)a) == std::tolower((unsigned char)b);
        });
        if (match != text.end()) found = devices[n];
    }
    SDL_free(devices);
    if (!found)
        log_line("no audio output device matches \"%.*s\": using the default", int(wanted.size()), wanted.data());
    return found ? found : SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;
}

// RECOMP_AUDIO_DUMP=<file>: also write the foreground output as raw 16-bit stereo at 48 kHz.
void open_dump() {
    static std::once_flag once;
    std::call_once(once, [] {
        if (const char *path = getenv("RECOMP_AUDIO_DUMP")) g_dump = fopen(path, "wb");
    });
}

void init_audio() {
    static std::once_flag once;
    std::call_once(once, [] {
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) log_line("no audio: %s", SDL_GetError());
        else if (int count = 0; SDL_AudioDeviceID *devices = SDL_GetAudioPlaybackDevices(&count)) {
            for (int n = 0; n < count; n++) log_line("audio output device: %s", SDL_GetAudioDeviceName(devices[n]));
            SDL_free(devices);
        }
    });
}

int Output::period_ms() const {
    SDL_AudioSpec spec{};
    int frames = 0;
    if (!SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(own.get()), &spec, &frames) || spec.freq <= 0 || frames <= 0)
        return 0;
    return (int)(((int64_t)frames * 1000 + spec.freq - 1) / spec.freq);
}

std::unique_ptr<Output> Output::open() {
    open_dump();
    init_audio();
    if (!SDL_WasInit(SDL_INIT_AUDIO)) return nullptr;
    const char *wanted = getenv("RECOMP_AUDIO_OUTPUT");
    const auto device = g_prepared_output ? g_prepared_output : output_device(wanted ? wanted : "");
    SDL_AudioSpec spec{SDL_AUDIO_S16, 2, kOutputRate};
    auto output = std::make_unique<Output>();
    output->own.reset(SDL_OpenAudioDeviceStream(device, &spec, nullptr, nullptr));
    if (!output->own) {
        log_line("no audio device: %s", SDL_GetError());
        return nullptr;
    }
    return output;
}

// The audio thread survives AXQuit. Reopen its paused device before the next session.
void start_stream(Ax &ax) {
    std::lock_guard lock(ax.stream_lock);
    ax.stream = Output::open();
    ax.playing = ax.reopen = false;
}

// Needs the runtime lock: it allocates guest memory.
void start() {
    Ax &ax = *g_ax;
    if (ax.started) {
        if (ax.reopen) start_stream(ax);
        return;
    }
    ax.started = true;
    uint32_t block = system_arena().alloc(kVoiceCount * kVoiceStructSize, 16);
    ax.voice_block = block;
    memset(MEM(block), 0, kVoiceCount * kVoiceStructSize);
    for (uint32_t n = 0; n < kVoiceCount; n++) {
        ax.voices[n].addr = block + n * kVoiceStructSize;
        st32(ax.voices[n].addr, n);
    }
    for (int device = 0; device < kDevices; device++) {
        ax.bus_pointers[device] = system_arena().alloc(kMaxChannels * 4, 4);
        for (int channel = 0; channel < kMaxChannels; channel++) {
            ax.bus_samples[device][channel] = system_arena().alloc(kOutputSamples * 4, 16);
            st32(ax.bus_pointers[device] + 4 * channel, ax.bus_samples[device][channel]);
        }
    }
    ax.callback_data = system_arena().alloc(16, 4);
    ax.post_pointers = system_arena().alloc(14 * 4, 4);
    ax.silent_channels = system_arena().alloc(4 * kOutputSamples * 4, 16);
    for (auto &buffer : ax.dma) {
        buffer = system_arena().alloc(kDmaBytes, 32);
        memset(MEM(buffer), 0, kDmaBytes);
    }
    start_stream(ax);
    int core = -1;
    if (GuestThread *caller = current_thread()) core = caller->core;
    else if (PPCContext *c = kernel::running_context()) core = (int)c->core;
    start_system_thread("audio", audio_thread, core, 14);
}

// Transition audio: snd_core gives the DSP a buffer of 16-bit big-endian samples, which it plays to
// the end on its own, through the launch that follows. The next title's AXInit stops it
// (stop_os_audio_transition, sndcore2 0x0200F5BC), and the DSP fades it out as the parameters ask:
// the Wii U Menu asks for 1200 frames at a gain of 10^(-1/36000) a sample (men.rpx 0x0236B548), 96 dB
// over 3.6 seconds. Here a host stream of its own plays it, outside every process.
constexpr uint32_t kTransitionParamsSize = 0x38;
// In the parameters: the sample data's size and address, the TV device mode (0x021165EC), whose
// mode 3 has six channels and modes 0 and 5 two, and the TV's and the GamePad's fades (the rate, the
// frames and whether to fade; sndcore2 __SetUpTransitionCntrl 0x0201B1A0).
constexpr uint32_t kTransitionDataSize = 0x08, kTransitionData = 0x10, kTransitionTvMode = 0x18;
constexpr uint32_t kTransitionFades[kDevices] = {0x1C, 0x2C};
constexpr uint32_t kSurroundMode = 3, kSurroundChannels = 6;
// Under the runtime lock.
std::array<uint8_t, kTransitionParamsSize> g_transition_params;
std::unique_ptr<Output> g_transition_stream;

struct Transition {
    std::vector<int16_t> samples; // stereo
    size_t played = 0;
    float gain = 1.0f, fade_rate = 1.0f;
    // Sample frames the fade takes; while it runs, the frames left.
    uint32_t fade_frames = 0, fading = 0;
};
// Shared with the thread that feeds the stream while it plays.
std::mutex g_transition_lock;
// Never destroyed: that thread may still run while the process exits.
Transition &g_transition = *new Transition;
bool g_transition_fed;
unsigned g_transition_generation;

uint32_t param_word(const uint8_t *params, uint32_t offset) {
    return (uint32_t)params[offset] << 24 | params[offset + 1] << 16 | params[offset + 2] << 8 | params[offset + 3];
}

// The first two channels of the parameters' sample data, as host samples.
std::vector<int16_t> transition_samples(const uint8_t *params) {
    uint32_t channels = param_word(params, kTransitionTvMode) == kSurroundMode ? kSurroundChannels : 2;
    uint32_t size = param_word(params, kTransitionDataSize), data = param_word(params, kTransitionData);
    // The host copies the samples. coreinit's buffer for them holds 9 MiB (__OSGetTransitionAudioBuffer).
    if (size > 0x900000 || !mapped_memory(data, size)) return {};
    uint32_t frames = size / (2 * channels);
    std::vector<int16_t> samples(2 * frames);
    for (uint32_t frame = 0; frame < frames; frame++)
        for (uint32_t channel = 0; channel < 2; channel++)
            samples[2 * frame + channel] = (int16_t)ld16(data + 2 * (frame * channels + channel));
    return samples;
}

// Under g_transition_lock: the next samples, up to `most`, with the fade and the volume applied.
size_t render_transition(int16_t *out, size_t most) {
    Transition &t = g_transition;
    size_t count = 0;
    while (count + 2 <= most && t.played < t.samples.size()) {
        for (int channel = 0; channel < 2; channel++)
            out[count++] = (int16_t)(t.samples[t.played++] * t.gain * g_master_volume);
        if (!t.fading) continue;
        t.gain *= t.fade_rate;
        if (--t.fading == 0) t.played = t.samples.size();
    }
    return count;
}

// Keeps a little more than a device period queued, so that a fade starts soon after it is asked for.
void feed_transition(unsigned generation) {
    constexpr int kBytesPerMs = kOutputRate * 2 * sizeof(int16_t) / 1000;
    int reserve = 0;
    for (;;) {
        {
            std::lock_guard lock(g_transition_lock);
            if (generation != g_transition_generation) return;
            if (!reserve) reserve = (g_transition_stream->period_ms() + 10) * kBytesPerMs;
            int16_t out[1024];
            while (g_transition_stream->queued() < reserve) {
                const size_t count = render_transition(out, std::size(out));
                if (!count) {
                    g_transition_fed = false;
                    return;
                }
                g_transition_stream->put(out, (int)(count * sizeof(int16_t)));
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
}

// AXInit: the transition audio that still plays fades out, or stops without a fade to ask for.
void stop_transition() {
    std::lock_guard lock(g_transition_lock);
    Transition &t = g_transition;
    if (t.fading || t.played >= t.samples.size()) return;
    if (t.fade_frames) t.fading = t.fade_frames;
    else t.played = t.samples.size();
}

void audio_on_pause(bool paused) {
    g_audio_paused.store(paused, std::memory_order_release);
    {
        std::lock_guard list_lock(g_ax_list_lock);
        for (Ax *ax : g_ax_list) {
            std::lock_guard slock(ax->stream_lock);
            if (!ax->stream || !ax->playing) continue;
            if (paused) ax->stream->pause();
            else ax->stream->play();
        }
    }
    std::lock_guard lock(g_transition_lock);
    if (!g_transition_stream) return;
    if (paused) g_transition_stream->pause();
    else g_transition_stream->play();
}
const int g_audio_pause_hook = (guest_on_pause(audio_on_pause, false), 0);

// Under g_audio_lock: a free voice, else the oldest voice of the lowest priority below `priority`
// (AXAcquireVoiceEx 0x02000EA8-0x02000F3C), else null.
Voice *choose_voice(Ax &ax, uint32_t priority) {
    Voice *chosen = nullptr;
    for (Voice &voice : ax.voices) {
        if (voice.dropping) continue;
        if (!voice.acquired) return &voice;
        if (voice.priority >= priority) continue;
        if (!chosen || voice.priority < chosen->priority ||
            (voice.priority == chosen->priority && voice.order < chosen->order))
            chosen = &voice;
    }
    return chosen;
}

// Runs a taken voice's callbacks as snd_core does, with interrupts disabled: the plain one with the
// voice only, then the Ex one with the voice, the owner's context and reason 0 (0x02000EEC-0x02000F0C).
// Needs the runtime lock, which it gives up meanwhile.
void run_drop_callbacks(PPCContext *c, const Voice &taken) {
    // On the recompiled coreinit the audio thread takes no interrupts to exclude.
    const bool host_threads = !kernel::runs_coreinit();
    sched_leave();
    uint32_t enabled = host_threads ? guest_call(c, hle_address("OSDisableInterrupts")) : 0;
    if (taken.callback) guest_call(c, taken.callback, taken.addr);
    if (taken.callback_ex) guest_call(c, taken.callback_ex, taken.addr, taken.context, 0);
    if (host_threads) guest_call(c, hle_address("OSRestoreInterrupts"), enabled);
    sched_enter();
}

// Takes a voice for a new owner. A voice taken from another owner is told through that owner's
// callbacks before it is reset and handed over.
uint32_t acquire(PPCContext *c, uint32_t priority, uint32_t callback, uint32_t callback_ex, uint32_t context) {
    Ax &ax = *g_ax;
    Voice *chosen;
    Voice taken;
    {
        std::lock_guard lock(g_audio_lock);
        chosen = choose_voice(ax, priority);
        if (!chosen) return 0;
        if (chosen->acquired) {
            taken = *chosen;
            chosen->dropping = true;
            set_running(*chosen, false);
        }
        chosen->acquired = true;
    }
    if (taken.acquired) run_drop_callbacks(c, taken);
    std::lock_guard lock(g_audio_lock);
    // AXQuit reset the voice meanwhile, and another owner may hold it now.
    if (taken.acquired && !chosen->dropping) return 0;
    uint32_t addr = chosen->addr;
    *chosen = Voice{.addr = addr,
                    .acquired = true,
                    .priority = priority,
                    .callback = callback,
                    .callback_ex = callback_ex,
                    .context = context,
                    .order = ax.next_order++};
    set_running(*chosen, false);
    return addr;
}

// Applies `change` to a voice under the audio lock.
template<typename Change>
void with_voice(uint32_t addr, Change change) {
    std::lock_guard lock(g_audio_lock);
    if (Voice *voice = voice_at(addr)) change(*voice);
}

void set_lowpass(Voice &voice, uint16_t a0, uint16_t b0) {
    voice.lowpass_a = int16_t(a0) / kUnity;
    voice.lowpass_b = int16_t(b0) / kUnity;
}

// The renderer is chosen before the audio thread starts, or for its next frame after AXQuit.
void init(uint32_t renderer) {
    g_ax->frame_samples = renderer == kRenderer48k ? kOutputSamples : kFrameSamples;
    start();
    stop_transition();
    g_ax->initialized = true;
}

} // namespace

// Prepare the selected device on the UI thread before Linux isolation restricts device access.
void audio_prepare_output(const char *wanted) {
    init_audio();
    if (!SDL_WasInit(SDL_INIT_AUDIO)) return;
    SDL_AudioSpec spec{SDL_AUDIO_S16, 2, kOutputRate};
    g_prepared_output = SDL_OpenAudioDevice(output_device(wanted ? wanted : ""), &spec);
    if (!g_prepared_output) log_line("no audio device: %s", SDL_GetError());
}

void audio_release_output() {
    std::lock_guard lock(g_transition_lock);
    ++g_transition_generation;
    g_transition_fed = false;
    g_transition = {};
    g_transition_params = {};
    g_transition_stream.reset();
    if (g_prepared_output) SDL_CloseAudioDevice(std::exchange(g_prepared_output, 0));
}

void audio_close_stream() {
    Ax &ax = *g_ax;
    std::lock_guard lock(ax.stream_lock);
    ax.stream.reset();
    ax.reopen = true;
}

extern "C" void host_SoundEntry(PPCContext *c) {
    // Mode zero uses the module's static work area without a locked-cache allocation.
    if (ARG(1) == 1) RETURN(guest_call(c, bundle_link("DRCVS_Initialize"), 0));
    if (ARG(1) == 2) guest_call(c, bundle_link("DRCVS_Quit"));
    RETURN(0);
}

HLE(AXInit) { init(kRenderer32k); }
// (AXInitParams *): the renderer is its first word.
HLE(AXInitWithParams) { init(ld32(ARG(0))); }
HLE_UNLOCKED(AXGetInputSamplesPerSec) { RETURN(sample_rate(g_ax->frame_samples)); }
HLE_UNLOCKED(AXGetRendererFreq) { RETURN(g_ax->frame_samples == kOutputSamples ? kRenderer48k : kRenderer32k); }
HLE_UNLOCKED(AXGetInputSamplesPerFrame) { RETURN(g_ax->frame_samples.load()); }
// The voices stop and are freed and the callbacks are dropped, so the next AXInit starts clean.
HLE(AXQuit) {
    Ax &ax = *g_ax;
    audio_close_stream();
    std::lock_guard lock(g_audio_lock);
    ax.initialized = false;
    for (Voice &voice : ax.voices) {
        voice = Voice{.addr = voice.addr};
        set_running(voice, false);
    }
    ax.frame_callbacks.clear();
    ax.frame_callback = 0;
    ax.post_mix = ax.exceed = ax.mixed_voices = 0;
    for (auto &stage : ax.upsample_stage) stage = 0;
    for (auto &device : ax.aux)
        for (AuxCallback &bus : device) bus = AuxCallback{};
    for (uint32_t &callback : ax.final_mix) callback = 0;
    ax.callback_mask.store(0, std::memory_order_release);
}
HLE(AXIsInit) { RETURN(g_ax->initialized); }
HLE_UNLOCKED(AXIsAudioOutReady) { RETURN(1); }
HLE_UNLOCKED(AXUserBegin) { RETURN(0); }
HLE_UNLOCKED(AXUserEnd) { RETURN(0); }
HLE_UNLOCKED(AXUserIsProtected) { RETURN(0); }
HLE_UNLOCKED(AXVoiceBegin) { RETURN(0); }
HLE_UNLOCKED(AXVoiceEnd) { RETURN(0); }
HLE_UNLOCKED(AXVoiceIsProtected) { RETURN(0); }
HLE_UNLOCKED(AXInitProfile) { RETURN(0); }
HLE_UNLOCKED(AXGetSwapProfile) { RETURN(0); }
HLE_UNLOCKED(AXGetMaxVoices) { RETURN(kVoiceCount); }
HLE_UNLOCKED(AXGetNumVoices) {
    std::lock_guard lock(g_audio_lock);
    RETURN(g_ax->mixed_voices);
}
// The software mixer has no DSP budget and never drops a voice for exceeding it.
HLE_UNLOCKED(AXGetDroppedVoiceCount) { RETURN(0); }
HLE_UNLOCKED(AXGetDspLoad) { c->f[1] = 0; }
HLE_UNLOCKED(AXSetDeviceUpsampleStage) {
    if (ARG(0) >= kDevices) RETURN(-1);
    g_ax->upsample_stage[ARG(0)] = ARG(1);
    RETURN(0);
}
HLE_UNLOCKED(AXGetDeviceUpsampleStage) {
    if (ARG(0) >= kDevices) RETURN(-1);
    st32(ARG(1), g_ax->upsample_stage[ARG(0)]);
    RETURN(0);
}
HLE(AIGetDMAStartAddr) { RETURN(g_ax->initialized ? g_ax->dma[0] : 0); }
HLE(AI2GetDMAStartAddr) { RETURN(g_ax->initialized ? g_ax->dma[1] : 0); }
HLE(AIGetDMALength) { RETURN(g_ax->initialized ? kDmaBytes : 0); }
HLE(AI2GetDMALength) { RETURN(g_ax->initialized ? kDmaBytes : 0); }
HLE(AXGetDeviceFinalOutput) {
    if (ARG(0) >= kDevices) RETURN(-1);
    std::lock_guard lock(g_audio_lock);
    uint32_t size = g_ax->initialized ? kDmaBytes : 0;
    if (ARG(2) < size) RETURN(-11);
    if (size) memmove(MEM(ARG(1)), MEM(g_ax->dma[ARG(0)]), size);
    st32(ARG(3), size / (2 * kOutputSamples));
    st32(ARG(3) + 4, 1);
    st32(ARG(3) + 16, size);
    RETURN(0);
}
// snd_core only logs "Not yet implemented" here (0x0200B298), so the call changes nothing.
HLE_UNLOCKED(AXSetMaxVoices) { RETURN(0); }
HLE_UNLOCKED(AXGetMode) { RETURN(0); }
HLE_UNLOCKED(AXGetDeviceMode) {
    st32(ARG(1), 0);
    RETURN(0);
}
HLE_UNLOCKED(AXUpdateDeviceModes) {}
HLE_UNLOCKED(AXGetDefaultMixerSelect) { RETURN(g_ax->default_mixer.load()); }
HLE_UNLOCKED(AXSetDefaultMixerSelect) {
    g_ax->default_mixer = ARG(0);
    RETURN(0);
}
// Both modes use linear until the default FIR tap and phase order are known.
HLE_UNLOCKED(AXSetDeviceLinearUpsampler) { RETURN(0); }
HLE_UNLOCKED(AXSetDeviceCompressor) { RETURN(0); }
HLE_UNLOCKED(AXPrepareEfxData) {}
// (parameters): kept until the start.
HLE(AXSetUpTransitionAudio) { memcpy(g_transition_params.data(), MEM(ARG(0)), kTransitionParamsSize); }
// Replaces any transition audio that still plays. Nonzero when it starts.
HLE(AXStartTransitionAudio) {
    const uint8_t *params = g_transition_params.data();
    Transition next;
    next.samples = transition_samples(params);
    // One fade for the one host stream: the TV's, or else the GamePad's.
    for (uint32_t fade : kTransitionFades) {
        if (!param_word(params, fade + 8)) continue;
        next.fade_rate = std::bit_cast<float>(param_word(params, fade));
        next.fade_frames = param_word(params, fade + 4) * kOutputSamples;
        break;
    }
    std::lock_guard lock(g_transition_lock);
    if (!g_transition_stream) g_transition_stream = Output::open();
    if (!g_transition_stream || next.samples.empty()) RETURN(0);
    g_transition = std::move(next);
    g_transition_stream->clear();
    if (!std::exchange(g_transition_fed, true)) std::thread(feed_transition, g_transition_generation).detach();
    if (g_audio_paused.load(std::memory_order_acquire)) RETURN(1);
    RETURN(g_transition_stream->play());
}

// (callback): returns the one it replaces.
HLE(AXRegisterFrameCallback) {
    start();
    std::lock_guard lock(g_audio_lock);
    uint32_t previous = g_ax->frame_callback;
    g_ax->frame_callback = ARG(0);
    update_callback_mask(*g_ax);
    RETURN(previous);
}
HLE(AXRegisterCallback) { impl_AXRegisterFrameCallback(c); }
HLE_UNLOCKED(AXRegisterPostFinalMixCallback) {
    std::lock_guard lock(g_audio_lock);
    g_ax->post_mix = ARG(0);
    update_callback_mask(*g_ax);
    RETURN(0);
}
HLE_UNLOCKED(AXGetPostFinalMixCallback) {
    std::lock_guard lock(g_audio_lock);
    st32(ARG(0), g_ax->post_mix);
    RETURN(0);
}
HLE_UNLOCKED(AXRegisterExceedCallback) {
    std::lock_guard lock(g_audio_lock);
    g_ax->exceed = ARG(0);
    update_callback_mask(*g_ax);
}
HLE(AXRegisterAppFrameCallback) {
    start();
    std::lock_guard lock(g_audio_lock);
    // The host keeps the list, so its length is bounded, far above what a title registers.
    if (g_ax->frame_callbacks.size() >= 64) RETURN(-1);
    g_ax->frame_callbacks.push_back(ARG(0));
    update_callback_mask(*g_ax);
    RETURN(0);
}
HLE_UNLOCKED(AXDeregisterAppFrameCallback) {
    std::lock_guard lock(g_audio_lock);
    std::erase(g_ax->frame_callbacks, ARG(0));
    update_callback_mask(*g_ax);
    RETURN(0);
}

static int aux_index(uint32_t device, uint32_t id, uint32_t bus) {
    if (device > 2) return -1;
    if (id >= (1u << device)) return -2;
    if (bus >= kAuxBuses) return -5;
    return (1u << device) - 1 + id;
}

// (device, device id, auxiliary bus, callback, context)
HLE_UNLOCKED(AXRegisterAuxCallback) {
    const uint32_t bus = ARG(2);
    int index = aux_index(ARG(0), ARG(1), bus);
    if (index < 0) RETURN(index);
    std::lock_guard lock(g_audio_lock);
    AuxCallback &callback = g_ax->aux[index][bus];
    callback.function = ARG(3);
    callback.context = ARG(4);
    update_callback_mask(*g_ax);
    RETURN(0);
}
HLE_UNLOCKED(AXGetAuxCallback) {
    const uint32_t bus = ARG(2);
    int index = aux_index(ARG(0), ARG(1), bus);
    if (index < 0) RETURN(index);
    std::lock_guard lock(g_audio_lock);
    const AuxCallback &callback = g_ax->aux[index][bus];
    if (ARG(3)) st32(ARG(3), callback.function);
    if (ARG(4)) st32(ARG(4), callback.context);
    RETURN(0);
}
// (device, device id, auxiliary bus, volume)
HLE_UNLOCKED(AXSetAuxReturnVolume) {
    const uint32_t bus = ARG(2);
    int index = aux_index(ARG(0), ARG(1), bus);
    if (index < 0) RETURN(index);
    std::lock_guard lock(g_audio_lock);
    g_ax->aux[index][bus].return_volume = (ARG(3) & 0xFFFF) / kUnity;
    RETURN(0);
}
HLE_UNLOCKED(AXRegisterDeviceFinalMixCallback) {
    std::lock_guard lock(g_audio_lock);
    if (ARG(0) < (uint32_t)kDevices) {
        g_ax->final_mix[ARG(0)] = ARG(1);
        update_callback_mask(*g_ax);
    }
    RETURN(0);
}
HLE_UNLOCKED(AXGetDeviceFinalMixCallback) {
    std::lock_guard lock(g_audio_lock);
    st32(ARG(1), ARG(0) < (uint32_t)kDevices ? g_ax->final_mix[ARG(0)] : 0);
    RETURN(0);
}

// (priority, callback, context) and (priority, callbackEx, context)
HLE(AXAcquireVoice) {
    start();
    RETURN(acquire(c, ARG(0), ARG(1), 0, ARG(2)));
}
HLE(AXAcquireVoiceEx) {
    start();
    RETURN(acquire(c, ARG(0), 0, ARG(1), ARG(2)));
}
// Freeing a voice from its drop callback corrupts snd_core's voice lists on the console; here it
// is refused, since the voice is about to pass to its new owner.
HLE_UNLOCKED(AXFreeVoice) {
    with_voice(ARG(0), [](Voice &voice) {
        if (voice.dropping) {
            log_line("AX: AXFreeVoice of voice %08x from its drop callback ignored", voice.addr);
            return;
        }
        voice.acquired = false;
        set_running(voice, false);
    });
}
// The voice moves to the head of its priority's list (0x02000DD4), so it is taken last there.
HLE_UNLOCKED(AXSetVoicePriority) {
    with_voice(ARG(0), [&](Voice &voice) {
        voice.priority = ARG(1);
        voice.order = g_ax->next_order++;
    });
}
HLE_UNLOCKED(AXSetVoiceType) {
    with_voice(ARG(0), [&](Voice &voice) { voice.streaming = ARG(1) == kVoiceTypeStream; });
}
HLE_UNLOCKED(AXSetVoiceMixerSelect) {}

HLE_UNLOCKED(AXSetVoiceState) {
    with_voice(ARG(0), [&](Voice &voice) { set_running(voice, ARG(1) == 1); });
}
HLE_UNLOCKED(AXIsVoiceRunning) {
    uint32_t running = 0;
    with_voice(ARG(0), [&](Voice &voice) { running = voice.running; });
    RETURN(running);
}
HLE_UNLOCKED(AXGetVoiceLoopCount) {
    uint32_t count = 0;
    with_voice(ARG(0), [&](Voice &voice) { count = voice.loop_count; });
    RETURN(count);
}

namespace {

// Offsets structure: format, looping flag, loop offset, end offset, current offset, data.
void set_offsets(PPCContext *c, uint32_t base) {
    with_voice(ARG(0), [&](Voice &voice) {
        uint32_t offsets = ARG(1);
        voice.format = ld16(offsets);
        voice.loop = ld16(offsets + 2) != 0;
        voice.data = ld32(offsets + 0x10);
        int64_t shift = base_shift(voice, base);
        voice.loop_offset = (uint32_t)(ld32(offsets + 4) + shift);
        voice.end_offset = (uint32_t)(ld32(offsets + 8) + shift);
        voice.current = (uint32_t)(ld32(offsets + 0x0C) + shift);
        voice.fraction = 0;
        voice.src_history = {};
        voice.loop_count = 0;
    });
}

void get_offsets(PPCContext *c, uint32_t base) {
    with_voice(ARG(0), [&](Voice &voice) {
        uint32_t offsets = ARG(1);
        int64_t shift = base_shift(voice, base);
        st16(offsets, voice.format);
        st16(offsets + 2, voice.loop);
        st32(offsets + 4, (uint32_t)(voice.loop_offset - shift));
        st32(offsets + 8, (uint32_t)(voice.end_offset - shift));
        st32(offsets + 0x0C, (uint32_t)(voice.current - shift));
        st32(offsets + 0x10, voice.data);
    });
}

} // namespace

HLE_UNLOCKED(AXCheckVoiceOffsets) {
    uint32_t record = ARG(0), base = ld32(record + 16);
    uint16_t format = ld16(record);
    auto segment = [&](uint32_t field) {
        uint32_t offset = ld32(record + field);
        if (format == kFormatPcm16) offset *= 2;
        if (format == kFormatAdpcm) offset = int32_t(offset) / 2 + (offset & 1);
        return (base + offset) >> 29;
    };
    RETURN(segment(4) == segment(8) && segment(8) == segment(12));
}

// DSP ADPCM header offsets and loop positions are in nibbles, including each frame's header.
HLE_UNLOCKED(AXDecodeAdpcmData) {
    uint32_t src = ARG(0), header = ARG(1), count = ARG(2), dest = ARG(3);
    if (!src || !header || int32_t(count) <= 0 || !dest) RETURN(0);
    uint32_t samples = ld32(header), loop = ld32(header + 16), end = ld32(header + 20), pos = ld32(header + 24);
    uint32_t nibbles = samples / 14 * 16 + (samples % 14 ? 2 + samples % 14 : 0);
    if (!samples || ld32(header + 4) != nibbles || ld16(header + 12) > 1 || ld16(header + 14) || loop > end ||
        pos > end || end >= nibbles)
        RETURN(0);
    uint16_t predictor = ld16(header + 62);
    int h1 = int16_t(ld16(header + 64)), h2 = int16_t(ld16(header + 66));
    uint32_t written = 0;
    while (written < count) {
        if (!(pos & 15)) {
            predictor = ld8(src + pos / 2);
            pos += 2;
        }
        if (pos > end || predictor >= 128) break;
        uint32_t coeff = header + 28 + (predictor >> 4) * 4;
        int byte = ld8(src + pos / 2);
        int nibble = (pos & 1) ? byte & 15 : byte >> 4;
        int delta = ((nibble ^ 8) - 8) * int16_t(1 << (predictor & 15));
        int64_t predicted = int64_t(int16_t(ld16(coeff))) * h1 + int64_t(int16_t(ld16(coeff + 2))) * h2;
        h2 = h1;
        h1 = std::clamp(delta + int((predicted + 1024) >> 11), -32768, 32767);
        st16(dest + 2 * written++, h1);
        if (++pos > end) {
            if (!ld16(header + 12)) break;
            pos = loop;
            predictor = ld16(header + 68);
            h1 = int16_t(ld16(header + 70));
            h2 = int16_t(ld16(header + 72));
        }
    }
    RETURN(written);
}
HLE_UNLOCKED(AXSetVoiceOffsets) { set_offsets(c, 0); }
HLE_UNLOCKED(AXSetVoiceOffsetsEx) { set_offsets(c, ARG(2)); }
HLE_UNLOCKED(AXGetVoiceOffsets) { get_offsets(c, 0); }
HLE_UNLOCKED(AXGetVoiceOffsetsEx) { get_offsets(c, ARG(2)); }

// (voice, sample base) -> current offset from that base
HLE_UNLOCKED(AXGetVoiceCurrentOffsetEx) {
    uint32_t offset = 0;
    with_voice(ARG(0), [&](Voice &voice) { offset = (uint32_t)(voice.current - base_shift(voice, ARG(1))); });
    RETURN(offset);
}
HLE_UNLOCKED(AXSetVoiceCurrentOffset) {
    with_voice(ARG(0), [&](Voice &voice) { voice.current = ARG(1); });
}
HLE_UNLOCKED(AXSetVoiceCurrentOffsetEx) {
    with_voice(ARG(0), [&](Voice &voice) { voice.current = (uint32_t)(ARG(1) + base_shift(voice, ARG(2))); });
}
HLE_UNLOCKED(AXSetVoiceEndOffset) {
    with_voice(ARG(0), [&](Voice &voice) { voice.end_offset = ARG(1); });
}
HLE_UNLOCKED(AXSetVoiceEndOffsetEx) {
    with_voice(ARG(0), [&](Voice &voice) { voice.end_offset = (uint32_t)(ARG(1) + base_shift(voice, ARG(2))); });
}
HLE_UNLOCKED(AXSetVoiceLoopOffset) {
    with_voice(ARG(0), [&](Voice &voice) { voice.loop_offset = ARG(1); });
}
HLE_UNLOCKED(AXSetVoiceLoopOffsetEx) {
    with_voice(ARG(0), [&](Voice &voice) { voice.loop_offset = (uint32_t)(ARG(1) + base_shift(voice, ARG(2))); });
}
HLE_UNLOCKED(AXSetVoiceLoop) {
    with_voice(ARG(0), [&](Voice &voice) { voice.loop = ARG(1) != 0; });
}

// As snd_core (worker 0x020124C0): a ratio above 8 is clamped to 8 and a negative one set to 0, and
// either is still applied, with -2 or -1. NaN converts to 0 there and is accepted.
constexpr double kMaxRatio = 8.0;
HLE_UNLOCKED(AXSetVoiceSrcRatio) {
    constexpr int32_t kRatioNegative = -1, kRatioTooLarge = -2;
    double ratio = c->f[1];
    int32_t result = 0;
    if (std::isnan(ratio)) ratio = 0.0;
    if (ratio > kMaxRatio) {
        ratio = kMaxRatio;
        result = kRatioTooLarge;
    }
    if (ratio < 0.0) {
        ratio = 0.0;
        result = kRatioNegative;
    }
    with_voice(ARG(0), [&](Voice &voice) { voice.ratio = uint32_t(ratio * 65536.0); });
    RETURN((uint32_t)result);
}
// Unlike AXSetVoiceSrcRatio, the parameter block supplies the full 16.16 step.
HLE_UNLOCKED(AXSetVoiceSrc) {
    with_voice(ARG(0), [&](Voice &voice) {
        voice.ratio = ld32(ARG(1));
        voice.fraction = ld16(ARG(1) + 4);
        for (int i = 0; i < 4; ++i) voice.src_history[i] = int16_t(ld16(ARG(1) + 6 + 2 * i));
    });
}
HLE_UNLOCKED(AXSetVoiceSrcType) {
    if (ARG(1) <= 4) with_voice(ARG(0), [&](Voice &voice) { voice.src_type = ARG(1); });
}

HLE_UNLOCKED(AXSetVoiceVe) {
    with_voice(ARG(0), [&](Voice &voice) { voice.volume = read_ramp(ARG(1)); });
}
HLE_UNLOCKED(AXSetVoiceVeDelta) {
    with_voice(ARG(0), [&](Voice &voice) { voice.volume.delta = (int16_t)ARG(1) / kUnity; });
}

// The legacy stereo records interleave left and right ramps for each bus.
static void stereo_mix(uint32_t address, int device, uint32_t mix, int buses) {
    with_voice(address, [&](Voice &voice) {
        for (int ch = 0; ch < kChannels[device]; ++ch)
            for (int bus = 0; bus < kBuses; ++bus)
                voice.mix[device][ch][bus] = ch < 2 && bus < buses ? read_ramp(mix + 8 * bus + 4 * ch) : Ramp{};
        rebuild_mix_mask(voice);
    });
}
HLE_UNLOCKED(AXSetVoiceMix) { stereo_mix(ARG(0), kTv, ARG(1), 4); }
HLE_UNLOCKED(AXSetVoiceDRCMix) { stereo_mix(ARG(0), 1, ARG(1), 2); }
// (voice, device, device id, mix): per channel, four buses of (volume, delta).
HLE_UNLOCKED(AXSetVoiceDeviceMix) {
    uint32_t device = ARG(1), mix = ARG(3);
    if (device >= (uint32_t)kDevices) RETURN(0);
    with_voice(ARG(0), [&](Voice &voice) {
        for (int channel = 0; channel < kChannels[device]; channel++)
            for (int bus = 0; bus < kBuses; bus++)
                voice.mix[device][channel][bus] = read_ramp(mix + channel * 16 + bus * 4);
        rebuild_mix_mask(voice);
    });
    RETURN(0);
}

// ADPCM structure: 16 coefficients, gain, predictor and scale, two history samples.
HLE_UNLOCKED(AXSetVoiceAdpcm) {
    with_voice(ARG(0), [&](Voice &voice) {
        for (int n = 0; n < 16; n++) voice.coefficients[n] = (int16_t)ld16(ARG(1) + 2 * n);
        voice.pred_scale = ld16(ARG(1) + 0x22);
        voice.history[0] = (int16_t)ld16(ARG(1) + 0x24);
        voice.history[1] = (int16_t)ld16(ARG(1) + 0x26);
        voice.loop_state_set = false;
    });
}
HLE_UNLOCKED(AXSetVoiceAdpcmLoop) {
    with_voice(ARG(0), [&](Voice &voice) {
        voice.loop_pred_scale = ld16(ARG(1));
        voice.loop_history[0] = (int16_t)ld16(ARG(1) + 2);
        voice.loop_history[1] = (int16_t)ld16(ARG(1) + 4);
        voice.loop_state_set = true;
    });
}

// One-pole low-pass. Structure: on, previous output, a0, b0.
HLE_UNLOCKED(AXSetVoiceLpf) {
    with_voice(ARG(0), [&](Voice &voice) {
        voice.lowpass = ld16(ARG(1)) == 1;
        voice.lowpass_state = (int16_t)ld16(ARG(1) + 2);
        set_lowpass(voice, ld16(ARG(1) + 4), ld16(ARG(1) + 6));
    });
}
HLE_UNLOCKED(AXSetVoiceLpfCoefs) {
    with_voice(ARG(0), [&](Voice &voice) { set_lowpass(voice, (uint16_t)ARG(1), (uint16_t)ARG(2)); });
}
// (cutoff frequency, a0 out, b0 out), at the renderer's rate.
HLE_UNLOCKED(AXComputeLpfCoefs) {
    const int rate = sample_rate(g_ax->frame_samples);
    float c0 = 2.0f - std::cos(2.0f * float(M_PI) * ARG(0) / rate);
    uint16_t b0 = uint16_t((c0 - std::sqrt(c0 * c0 - 1.0f)) * kUnity);
    st16(ARG(1), 0x7fff - b0);
    st16(ARG(2), b0);
}

// Biquad. Structure: on, two previous inputs, two previous outputs, b0, b1, b2, a1, a2 with
// coefficients in 2.14 fixed point.
HLE_UNLOCKED(AXSetVoiceBiquad) {
    constexpr float kOne = 16384.0f;
    with_voice(ARG(0), [&](Voice &voice) {
        uint32_t data = ARG(1);
        voice.biquad = ld16(data) == 2;
        for (int n = 0; n < 2; n++) voice.biquad_x[n] = (int16_t)ld16(data + 2 + 2 * n);
        for (int n = 0; n < 2; n++) voice.biquad_y[n] = (int16_t)ld16(data + 6 + 2 * n);
        for (int n = 0; n < 3; n++) voice.biquad_b[n] = (int16_t)ld16(data + 10 + 2 * n) / kOne;
        for (int n = 0; n < 2; n++) voice.biquad_a[n] = (int16_t)ld16(data + 16 + 2 * n) / kOne;
    });
}
HLE_UNLOCKED(AXSetVoiceBiquadCoefs) {
    constexpr float kOne = 16384.0f;
    with_voice(ARG(0), [&](Voice &voice) {
        for (int n = 0; n < 3; n++) voice.biquad_b[n] = (int16_t)c->r[4 + n] / kOne;
        for (int n = 0; n < 2; n++) voice.biquad_a[n] = (int16_t)c->r[7 + n] / kOne;
    });
}

// The host mixer does not model interaural delay.
HLE_UNLOCKED(AXSetVoiceItdOn) {}
HLE_UNLOCKED(AXSetVoiceItdTarget) {}

// The Wii Remote speakers and the GamePad's virtual surround are not present.
HLE_UNLOCKED(AXSetVoiceRmtOn) {}
HLE_UNLOCKED(AXSetVoiceRmtIIR) {}
HLE_UNLOCKED(AXSetVoiceRmtIIRCoefs) {}
HLE_UNLOCKED(AXRmtGetSamplesLeft) { RETURN(0); }
HLE_UNLOCKED(AXRmtGetSamples) { RETURN(0); }
HLE_UNLOCKED(AXRmtAdvancePtr) { RETURN(0); }
HLE_UNLOCKED(AXGetDRCVSMode) {
    if (ARG(0)) st32(ARG(0), g_ax->drc_vs_mode.load(std::memory_order_relaxed));
    RETURN(0);
}
HLE_UNLOCKED(AXSetDRCVSMode) {
    if (ARG(0) > 2) RETURN(-13);
    g_ax->drc_vs_mode.store(ARG(0), std::memory_order_relaxed);
    RETURN(0);
}
HLE_UNLOCKED(AXSetDRCVSLC) { RETURN(0); }
HLE_UNLOCKED(AXSetDRCVSSpeakerPosition) { RETURN(0); }
HLE_UNLOCKED(AXSetDRCVSSurroundDepth) { RETURN(0); }
HLE_UNLOCKED(AXSetDRCVSDownmixBalance) { RETURN(0); }
HLE_UNLOCKED(AXSetDRCVSSurroundLevelGain) { RETURN(0); }
HLE_UNLOCKED(AXSetDRCVSOutputGain) { RETURN(0); }
