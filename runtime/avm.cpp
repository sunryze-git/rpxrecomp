// avm: TV output settings of a console on HDMI at 1080p, 16:9, and the scan buffers and vsync
// callbacks of programs that present without GX2. Changes last for the run. dmae is a separate
// library; its functions are here too.
#include "avm.h"
#include "frame_timeline.h"
#include "kernel.h"
#include "latte_render.h"
#include "runtime.h"
#include <algorithm>
#include <bit>
#include <chrono>
#include <mutex>

using avm::ScanBuffer;

namespace {

// Values as wut's avm/tv.h and tve/tve.h number them.
constexpr uint32_t kPortHdmi = 0, kResolution1080p = 7, kAspect16x9 = 1;
constexpr uint32_t kHdmiStateReady = 5, kAudioStereo = 1;

struct TvSettings {
    uint32_t port = kPortHdmi, resolution = kResolution1080p, aspect = kAspect16x9;
    uint32_t audio = kAudioStereo, underscan = 0, rca = 0, driver_mode = 0;
    uint32_t drc_audio = 0;
    uint32_t tv_dimming = 0, drc_dimming = 0, compat_output = 0;
    uint32_t encoding_hint = 0;
};
TvSettings g_tv;

constexpr int kTv = 0, kDrc = 1;

struct ScanOutput {
    ScanBuffer buffer;
    uint64_t owner = 0;
    uint32_t pitch_pixels = 0;
    uint32_t depth = 2;
    float dc_gamma = 1.f;
    // Titles can start flipping without an explicit enable. The first flip establishes ownership.
    bool enabled = true;
};
std::mutex g_scan_lock;
std::atomic<void (*)()> g_flip_wake{nullptr};
ScanOutput g_scan[2] = {{{0, 1280, 720}}, {{0, 854, 480}}};
bool g_drh_capture = false;
uint32_t g_drc_scan_mode = 0;
uint64_t g_vblank_time = 0;
bool g_drc_eye = false;

// The program's vsync callback per output, under g_scan_lock, and whether the thread that runs
// them has started, under the runtime lock.
struct Callback { uint32_t function = 0, context = 0; };
struct Vsync {
    std::array<Callback, 4> callbacks[2]{};
    std::array<std::atomic<uint32_t>, 2> drc_connect_callbacks{};
    bool flipped[2] = {};
    float gamma[2] = {1.f, 1.f};
    bool started = false;
    bool in_vblank = false;
    bool display_mapped = false;
    ppc_func_t *screen_flip = nullptr;
    std::atomic<bool> osscreen = false;
};
ProcessLocal<Vsync> g_vsync;

void scan_set_enabled(int output, bool enabled) {
    std::lock_guard lock(g_scan_lock);
    g_scan[output].enabled = enabled;
}
void scan_set_size(int output, uint32_t width, uint32_t height) {
    std::lock_guard lock(g_scan_lock);
    g_scan[output].buffer.width = width;
    g_scan[output].buffer.height = height;
}
int clear_vsync_callback(int output, uint32_t function) {
    std::lock_guard lock(g_scan_lock);
    for (auto &slot : g_vsync->callbacks[output]) {
        if (slot.function == function && function) {
            slot = {};
            return 0;
        }
    }
    return -4;
}
void scan_set_pitch(int output, uint32_t pitch) {
    std::lock_guard lock(g_scan_lock);
    g_scan[output].pitch_pixels = pitch;
}
void scan_set_format(int output, uint32_t depth, uint32_t format) {
    std::lock_guard lock(g_scan_lock);
    g_scan[output].depth = depth;
    g_scan[output].buffer.format_class = format;
}
void scan_flip(int output, uint32_t addr) {
    {
        std::lock_guard lock(g_scan_lock);
        ScanBuffer &buffer = g_scan[output].buffer;
        g_scan[output].owner = current_process().instance;
        buffer.addr = addr & ~255u;
        uint32_t pitch = g_scan[output].pitch_pixels;
        if (!pitch) pitch = (buffer.width + 31) / 32 * 32;
        buffer.pitch = pitch * (g_scan[output].depth == 1 ? 2 : 4);
        buffer.flips++;
        if (!g_vsync->flipped[output]) g_scan[output].dc_gamma = g_vsync->gamma[output];
        g_vsync->flipped[output] = true;
        static const bool latte_log = getenv("RECOMP_LATTE_LOG") != nullptr;
        if (latte_log)
            log_line("AVM %s flip %llu address=%08X pitch=%u", output == kTv ? "TV" : "DRC",
                     (unsigned long long)buffer.flips, addr, buffer.pitch);
    }
    if (auto wake = g_flip_wake.load(std::memory_order_acquire)) wake();
}

// Runs the vsync callbacks of both outputs at the display rate, as the display interrupt would.
void vsync_thread(PPCContext *c) {
    auto next = std::chrono::steady_clock::now();
    guest_clock::VsyncPeriod periods;
    uint64_t pause_gen = guest_pause_generation();
    for (;;) {
        using Clock = std::chrono::steady_clock;
        const auto start = frame_timeline::enabled ? Clock::now() : Clock::time_point{};
        if (guest_clock::enabled()) {
            system_thread_sleep(c, std::chrono::nanoseconds(guest_clock::vsync_sleep_ns()));
        } else {
            auto now = std::chrono::steady_clock::now();
            auto period = std::chrono::nanoseconds(periods.next_ns());
            next = std::max(next + period, now);
            system_thread_sleep(c, next - now);
        }
        if (frame_timeline::enabled) {
            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start);
            frame_timeline::vsync_ns.fetch_add(ns.count(), std::memory_order_relaxed);
            frame_timeline::wakes.fetch_add(1, std::memory_order_relaxed);
        }
        if (current_process().exiting || guest_is_paused()) {
            sched_enter();
            sched_leave();
        }
        if (const uint64_t gen = guest_pause_generation(); gen != pause_gen) {
            pause_gen = gen;
            next = std::chrono::steady_clock::now();
        }
        if (g_vsync->osscreen) {
            sched_enter();
            if (kernel::foreground_bucket(current_process()).second) latte::present_osscreen(avm::kDisplayPage);
            sched_leave();
        }
        {
            std::lock_guard lock(g_scan_lock);
            g_vblank_time = os_ticks();
            g_vsync->in_vblank = true;
            if (g_drc_scan_mode == 1) g_drc_eye = !g_drc_eye;
        }
        current_process().notify_vblank();
        for (int output : {kTv, kDrc}) {
            std::array<Callback, 4> callbacks;
            {
                std::lock_guard lock(g_scan_lock);
                callbacks = g_vsync->callbacks[output];
            }
            uint32_t old_sp = c->r[1], sp = old_sp - 0x40, entry = sp + 0x20;
            st32(sp, old_sp);
            c->r[1] = sp;
            st32(entry, output == kTv ? 2 : 6);
            st32(entry + 4, 3);
            st64(entry + 8, 0);
            for (auto cb : callbacks)
                if (cb.function) guest_call(c, cb.function, entry, cb.context);
            c->r[1] = old_sp;
        }
        {
            std::lock_guard lock(g_scan_lock);
            g_vsync->in_vblank = false;
        }
        if (auto wake = g_flip_wake.load(std::memory_order_acquire)) wake();
    }
}

void start_vsync() {
    if (g_vsync->started) return;
    g_vsync->started = true;
    start_system_thread("vsync", vsync_thread);
}

// Starting the callback thread allocates guest memory under the runtime lock.
int set_vsync_callback(int output, uint32_t callback, uint32_t context) {
    {
        std::lock_guard lock(g_scan_lock);
        auto &slots = g_vsync->callbacks[output];
        auto slot = std::find_if(slots.begin(), slots.end(), [](Callback cb) { return !cb.function; });
        if (slot == slots.end()) return -3;
        *slot = {callback, context};
    }
    if (callback) start_vsync();
    return 0;
}

} // namespace

static void check_osscreen() {
    static const bool render = latte::render_enabled();
    if (render && g_vsync->display_mapped && !g_vsync->osscreen &&
        ((ld32(avm::kDisplayPage + 0x100) | ld32(avm::kDisplayPage + 0x900)) & 1)) {
        g_vsync->osscreen = true;
        start_vsync();
    }
}

ppc_func_t *avm::bind_screen_flip(ppc_func_t *flip) {
    g_vsync->screen_flip = flip;
    return [](PPCContext *c) {
        g_vsync->screen_flip(c);
        // Coreinit can translate a MEM2 framebuffer without entering the kernel.
        if (!g_vsync->osscreen) {
            sched_enter();
            check_osscreen();
            sched_leave();
        }
    };
}

void avm::translate_display_address(uint32_t address) {
    if (!g_vsync->display_mapped) {
        if (address != 0x0C200000) return;
        mem_commit(kDisplayPage, 4096);
        st32(kDisplayPage + 0x134, 1280);
        st32(kDisplayPage + 0x138, 720);
        st32(kDisplayPage + 0x934, 854);
        st32(kDisplayPage + 0x938, 480);
        g_vsync->display_mapped = true;
    }
    // OSScreen enables a pipe before translating its first framebuffer.
    check_osscreen();
}

bool avm::scan_buffers(ScanBuffer (&out)[2]) {
    std::lock_guard lock(g_scan_lock);
    if (g_vsync->in_vblank) return false;
    for (unsigned i = 0; i < 2; i++) {
        const auto &pipe = g_scan[i];
        out[i] = pipe.enabled && pipe.owner == current_process().instance ? pipe.buffer : ScanBuffer{};
    }
    return true;
}

void avm::set_flip_wake(void (*wake)()) {
    g_flip_wake.store(wake, std::memory_order_release);
}

// The read and get functions write one value and report success.
#define AVM_READ(name, field)                                                                  \
    HLE_UNLOCKED(name) {                                                                       \
        if (ARG(0)) st32(ARG(0), g_tv.field);                                                  \
        RETURN(1);                                                                             \
    }
AVM_READ(AVMReadSystemPortConfig, port)
AVM_READ(AVMReadSystemVideoResConfig, resolution)
AVM_READ(AVMReadSystemAspectRatioConfig, aspect)
AVM_READ(AVMReadSystemTVAudioConfig, audio)
AVM_READ(AVMReadSystemTVUnderScanConfig, underscan)
AVM_READ(AVMReadSystemRCAConfig, rca)
AVM_READ(AVMReadSystemDriverModeConfig, driver_mode)
AVM_READ(AVMGetCurrentPort, port)
AVM_READ(AVMGetTVScanMode, resolution)
AVM_READ(AVMGetTVAspectRatio, aspect)
AVM_READ(AVMGetTVUnderScan, underscan)
AVM_READ(AVMGetTVAudioMode, audio)
AVM_READ(AVMGetDRCSystemAudioMode, drc_audio)
AVM_READ(AVMGetRCA, rca)

#define AVM_WRITE(name, field)                                                                 \
    HLE_UNLOCKED(name) {                                                                       \
        g_tv.field = ARG(0);                                                                   \
        RETURN(1);                                                                             \
    }
AVM_WRITE(AVMWriteSystemVideoOutConfig, port)
AVM_WRITE(AVMWriteSystemVideoResConfig, resolution)
AVM_WRITE(AVMWriteSystemAspectRatioConfig, aspect)
AVM_WRITE(AVMWriteSystemTVAudioConfig, audio)
AVM_WRITE(AVMWriteSystemTVUnderScanConfig, underscan)
AVM_WRITE(AVMWriteSystemRCAConfig, rca)
AVM_WRITE(AVMWriteSystemDriverModeConfig, driver_mode)
AVM_WRITE(AVMSetTVUnderScan, underscan)
AVM_WRITE(AVMEnableTVDimming, tv_dimming)
AVM_WRITE(AVMEnableDRCDimming, drc_dimming)
AVM_WRITE(AVMSetTVScanResolution, resolution)
AVM_WRITE(AVMSetRCA, rca)
AVM_WRITE(AVMSetTVAspectRatioAsync, aspect)
AVM_WRITE(AVMSetTVAudioModeAsync, audio)
AVM_WRITE(AVMSetSystemDRCAudioMode, drc_audio)

HLE_UNLOCKED(AVMSetTVUnderScanParam) {
    if (ARG(0) > 20) RETURN(-1);
    g_tv.underscan = ARG(0);
    RETURN(0);
}
HLE_UNLOCKED(AVMGetTVStereoCapability) {
    if (ARG(0)) st32(ARG(0), 0);
    RETURN(1);
}
HLE_UNLOCKED(AVMSetVideoEncodingHint) {
    g_tv.encoding_hint = (ARG(0) << 24) | (uint8_t(ARG(1)) << 16) | (uint8_t(ARG(2)) << 8) | uint8_t(ARG(3));
    RETURN(0);
}
HLE_UNLOCKED(AVMSetCompatOutputSel) {
    if (ARG(0) < 1 || ARG(0) > 3) RETURN(0);
    g_tv.compat_output = ARG(0);
    RETURN(1);
}
// There is no Wii compatibility display controller or protected HDMI link.
HLE_UNLOCKED(AVMSet4in1WiiCompat) { RETURN(0); }
HLE_UNLOCKED(AVMSetDCWiiCompat) { RETURN(0); }
HLE_UNLOCKED(AVMSetHDCPEnable) { RETURN(0); }
HLE_UNLOCKED(TVEDisableVideoOut) { scan_set_enabled(kTv, false); }

// The host applies settings immediately. Complete the {context, callback} request inline.
static void complete_tv_setting(PPCContext *c, uint32_t async) {
    if (!async || !mapped_memory(async, 8)) return;
    uint32_t callback = ld32(async + 4);
    if (callback) guest_call(c, callback, 0, ld32(async));
}

HLE_UNLOCKED(AVMSetTVOutPortAsync) {
    g_tv.port = ARG(0);
    g_tv.resolution = ARG(1);
    complete_tv_setting(c, ARG(2));
    RETURN(0);
}
HLE_UNLOCKED(AVMSetTVScanResolutionAsync) {
    g_tv.resolution = ARG(0);
    complete_tv_setting(c, ARG(1));
    RETURN(0);
}
HLE_UNLOCKED(AVMSetDefaultSystemConfig) {
    g_tv = TvSettings{};
    RETURN(1);
}
HLE_UNLOCKED(AVMCreateSystemConfigFile) { RETURN(1); }
HLE_UNLOCKED(AVMDeleteSystemConfigFile) { RETURN(1); }
HLE_UNLOCKED(AVMGetHotplugState) {
    if (ARG(0)) st32(ARG(0), 1);
    RETURN(1);
}
HLE_UNLOCKED(AVMGetHDMIState) {
    if (ARG(0)) st32(ARG(0), kHdmiStateReady);
}
HLE_UNLOCKED(AVMGetAnalogDTVStatus) {
    if (ARG(0)) st32(ARG(0), 0);
    RETURN(1);
}
// The connected TV's EDID is not known; report none.
HLE_UNLOCKED(AVMGetEDIDInfo) { RETURN(0); }
HLE_UNLOCKED(AVMIsSameTV) { RETURN(-2); }
HLE_UNLOCKED(AVMUpdateSystemEDIDInfo) { RETURN(-2); }
HLE_UNLOCKED(AVMIsAVOutReady) { RETURN(1); }

// Flip(mask, queue, physical address). Publish the primary surface for each output.
HLE_UNLOCKED(AVMFlipTVScanBufferEx) {
    if (ARG(0) & 1) scan_flip(kTv, ARG(2));
    RETURN(1);
}
HLE_UNLOCKED(AVMFlipTVScanBuffer) {
    if (ARG(0) & 1) scan_flip(kTv, ARG(2));
    RETURN(1);
}
HLE_UNLOCKED(AVMFlipDRCScanBuffer) {
    if (ARG(0) & 1) scan_flip(kDrc, ARG(2));
    RETURN(1);
}

HLE_UNLOCKED(AVMSetTVEnable) {
    scan_set_enabled(kTv, ARG(0));
    RETURN(1);
}
HLE_UNLOCKED(AVMSetDRCEnable) {
    scan_set_enabled(kDrc, ARG(0));
    RETURN(1);
}
// (width, height) of the picture in pixels.
HLE_UNLOCKED(AVMSetTVScale) {
    scan_set_size(kTv, ARG(0), ARG(1));
    RETURN(1);
}
HLE_UNLOCKED(AVMSetDRCScale) {
    scan_set_size(kDrc, ARG(0), ARG(1));
    RETURN(1);
}

HLE(AVMSetTVVsyncCallback) {
    RETURN(set_vsync_callback(kTv, ARG(0), ARG(1)));
}
HLE(AVMSetDRCVsyncCallback) {
    RETURN(set_vsync_callback(kDrc, ARG(0), ARG(1)));
}
// Scanout uses the host surface directly, without configuring the DC or HDCP.
HLE_UNLOCKED(AVMSetTVSurfaceMode) { RETURN(0); }
HLE_UNLOCKED(AVMSetDRCSurfaceMode) { RETURN(0); }
HLE_UNLOCKED(AVMIsHDCPOn) { RETURN(0); }
// AVM reports the already connected GamePad during registration.
HLE_UNLOCKED(AVMSetDRCConnectCallback) {
    const uint32_t index = ARG(0), callback = ARG(1);
    if (index >= g_vsync->drc_connect_callbacks.size()) RETURN(0);
    uint32_t previous = g_vsync->drc_connect_callbacks[index].exchange(callback, std::memory_order_relaxed);
    if (index == 0 && callback) guest_call(c, callback, index, 1);
    RETURN(previous);
}
HLE_UNLOCKED(AVMClearTVVsyncCallback) {
    RETURN(clear_vsync_callback(kTv, ARG(0)));
}
HLE_UNLOCKED(AVMClearDRCVsyncCallback) {
    RETURN(clear_vsync_callback(kDrc, ARG(0)));
}

HLE_UNLOCKED(AVMIsTVFirstFlippDone) {
    std::lock_guard lock(g_scan_lock);
    RETURN(g_vsync->flipped[kTv]);
}
HLE_UNLOCKED(AVMIsDRCFirstFlippDone) {
    std::lock_guard lock(g_scan_lock);
    RETURN(g_vsync->flipped[kDrc]);
}
HLE_UNLOCKED(AVMGetDRCVertCount) {
    std::lock_guard lock(g_scan_lock);
    const uint64_t period = guest_clock::ticks_per_frame();
    RETURN(((os_ticks() - g_vblank_time) % period) * 480 / period);
}
HLE_UNLOCKED(AVMGetDRCCurrentEye) {
    std::lock_guard lock(g_scan_lock);
    RETURN(g_drc_scan_mode == 1 && g_drc_eye);
}
HLE_UNLOCKED(AVMGetMirroringMode) { RETURN(0); }
namespace {
int set_gamma(int output, float gamma) {
    float inverse = 1.f / gamma;
    if (!(inverse > 0)) return 0;
    unsigned percent = 70;
    while (percent < 130 && percent / 100.f < inverse) percent += 5;
    std::lock_guard lock(g_scan_lock);
    g_scan[output].dc_gamma = g_vsync->gamma[output] = percent / 100.f;
    return 1;
}
int report_gamma(int output, uint32_t address, bool dc) {
    std::lock_guard lock(g_scan_lock);
    if (address) st32(address, std::bit_cast<uint32_t>(dc ? g_scan[output].dc_gamma : g_vsync->gamma[output]));
    return 1;
}
}
HLE_UNLOCKED(AVMSetTVGamma) { RETURN(set_gamma(kTv, c->f[1])); }
HLE_UNLOCKED(AVMSetDRCGamma) { RETURN(set_gamma(kDrc, c->f[1])); }
HLE_UNLOCKED(AVMGetTVGamma) { RETURN(report_gamma(kTv, ARG(0), false)); }
HLE_UNLOCKED(AVMGetDRCGamma) { RETURN(report_gamma(kDrc, ARG(0), false)); }
HLE_UNLOCKED(__AVMGetTVGammaDC) { RETURN(report_gamma(kTv, ARG(0), true)); }
HLE_UNLOCKED(__AVMGetDRCGammaDC) { RETURN(report_gamma(kDrc, ARG(0), true)); }
HLE_UNLOCKED(__AVMGetTVGammaBias) {
    if (ARG(0)) st32(ARG(0), std::bit_cast<uint32_t>(1.f));
    RETURN(1);
}
HLE_UNLOCKED(__AVMGetDRCGammaBias) {
    if (ARG(0)) st32(ARG(0), std::bit_cast<uint32_t>(1.f));
    RETURN(1);
}
HLE_UNLOCKED(AVMGetDRCMode) {
    if (ARG(0)) st32(ARG(0), 1);
    RETURN(1);
}
HLE_UNLOCKED(AVMGetDRCScanMode) {
    std::lock_guard lock(g_scan_lock);
    if (ARG(0)) st32(ARG(0), g_drc_scan_mode);
    RETURN(1);
}

HLE_UNLOCKED(AVMSetTVScaleParam) { scan_set_size(kTv, ARG(0), ARG(1)); RETURN(1); }
HLE_UNLOCKED(AVMSetTVBufferAttr) { scan_set_pitch(kTv, ARG(2)); RETURN(1); }
HLE_UNLOCKED(AVMSetDRCBufferAttr) { scan_set_pitch(kDrc, ARG(2)); RETURN(1); }
HLE_UNLOCKED(AVMSetTVBufferAttrParam) { scan_set_pitch(kTv, ARG(2)); RETURN(1); }
HLE_UNLOCKED(AVMSetTVBufferPitch) { scan_set_pitch(kTv, ARG(0)); RETURN(1); }
// AVM forwards DCGetPitch's status and 14-bit pixel pitch.
HLE_UNLOCKED(AVMGetTVBufferPitch) {
    std::lock_guard lock(g_scan_lock);
    if (!ARG(0)) RETURN(-1);
    st32(ARG(0), g_scan[kTv].pitch_pixels & 0x3FFF);
    RETURN(0);
}
HLE_UNLOCKED(AVMSetDRCBufferPitch) { scan_set_pitch(kDrc, ARG(0)); RETURN(1); }
HLE_UNLOCKED(AVMSetTVRenderAttr) { scan_set_format(kTv, ARG(0), ARG(1)); RETURN(1); }
HLE_UNLOCKED(AVMSetDRCRenderAttr) { scan_set_format(kDrc, ARG(0), ARG(1)); RETURN(1); }
HLE_UNLOCKED(AVMSetDRCScanMode) {
    std::lock_guard lock(g_scan_lock);
    if (ARG(0) != 0 && ARG(0) != 1 && ARG(0) != 3) RETURN(0);
    g_drc_scan_mode = ARG(0);
    RETURN(1);
}
HLE_UNLOCKED(AVMSetRenderAttr) { RETURN(1); }
// The host display has no DC enable bits or DRH power transition.
HLE_UNLOCKED(AVMSetTVBits) {
    if (ARG(0) == 3) RETURN(ARG(1) <= 255);
    RETURN(ARG(0) == 1 || ARG(0) == 2);
}
HLE_UNLOCKED(AVMSetDRHStateInCafe) { RETURN(0); }
HLE_UNLOCKED(AVMWaitTVEComp) { RETURN(1); }
HLE_UNLOCKED(AVMSetDRHVideoCapture) {
    g_drh_capture = ARG(0);
    RETURN(1);
}
HLE_UNLOCKED(AVMIsDRHVideoCaptureOn) { RETURN(g_drh_capture); }

// Operations finish as they start, so every timestamp is already done.
// (dst, value, word count)
HLE_UNLOCKED(DMAEFillMemPhys) {
    uint32_t words = ARG(2);
    if (!words || words > UINT32_MAX / 4 || (ARG(0) & 3)) return return_u64(c, 0);
    auto *dst = mapped_memory(ARG(0), words * 4);
    if (!dst) return return_u64(c, 0);
    std::fill_n(reinterpret_cast<uint32_t *>(dst), words, __builtin_bswap32(ARG(1)));
    return_u64(c, 1);
}
// The kernel maps physical addresses identically to effective addresses.
HLE_UNLOCKED(DMAEFillMem) { impl_DMAEFillMemPhys(c); }
// (dst, src, word count, swap mode: none, 16, 32, 64 bit units)
HLE_UNLOCKED(DMAECopyMem) {
    const uint32_t words = ARG(2);
    if (!words) return return_u64(c, 1);
    if (words > UINT32_MAX / 4) return return_u64(c, 0);
    const size_t bytes = words * 4;
    uint8_t *dst = mapped_memory(ARG(0), words * 4);
    const uint8_t *src = mapped_memory(ARG(1), words * 4);
    if (!dst || !src) return return_u64(c, 0);
    memmove(dst, src, bytes);
    switch (ARG(3)) {
    case 1:
        for (size_t at = 0; at + 2 <= bytes; at += 2) {
            uint16_t v;
            memcpy(&v, dst + at, 2);
            v = __builtin_bswap16(v);
            memcpy(dst + at, &v, 2);
        }
        break;
    case 2:
        for (size_t at = 0; at + 4 <= bytes; at += 4) {
            uint32_t v;
            memcpy(&v, dst + at, 4);
            v = __builtin_bswap32(v);
            memcpy(dst + at, &v, 4);
        }
        break;
    case 3:
        for (size_t at = 0; at + 8 <= bytes; at += 8) {
            uint64_t v;
            memcpy(&v, dst + at, 8);
            v = __builtin_bswap64(v);
            memcpy(dst + at, &v, 8);
        }
        break;
    default: break;
    }
    return_u64(c, 1);
}
HLE_UNLOCKED(DMAEWaitDone) { RETURN(1); }
