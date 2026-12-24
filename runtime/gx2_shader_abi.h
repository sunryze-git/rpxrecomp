// Shared Vulkan 1.3 shader ABI contract for GX2 shader translation and recording.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

namespace gx2::abi {

inline constexpr uint32_t kShaderAbiVersion = 5;

// Descriptor sets and bindings.
inline constexpr uint32_t kBindlessSet = 0;
inline constexpr uint32_t kBindlessImageBinding = 0;
inline constexpr uint32_t kBindlessSamplerBinding = 1;
inline constexpr uint32_t kFragmentTextureSet = 1;
inline constexpr uint32_t kConversionSet = 1;
inline constexpr uint32_t kConversionSourceBinding = 0;
inline constexpr uint32_t kConversionDestBinding = 1;

// Bindless capacity targets and minimum required device limits.
inline constexpr uint32_t kTargetBindlessImages = 16384;
inline constexpr uint32_t kTargetBindlessSamplers = 1024;
inline constexpr uint32_t kMinBindlessSlots = 64;

// Specialization constant IDs for vertex and fragment stages.
inline constexpr uint32_t kSpecIdZRemap = 0;
inline constexpr uint32_t kSpecIdZClamp = 1;
inline constexpr uint32_t kSpecIdAlphaTest = 2;
inline constexpr uint32_t kSpecIdSoftBorder = 3;
// kSpecIdAlphaTest bits: run the alpha test, discard by DB_ALPHA_TO_MASK at one sample, and the
// register's OFFSET0-3 in bits 8-15.
inline constexpr uint32_t kAlphaTestEnable = 1u;
inline constexpr uint32_t kAlphaToMaskDiscard = 2u;
inline constexpr uint32_t kAlphaToMaskOffsets = 0xFF00u;

// Sentinel in TextureRecord::sampler_slot and TextureUseDesc::sampler_unit for samplerless fetches.
inline constexpr uint32_t kSamplerlessSlot = 0xFFFFFFFFu;

// Graphics can reuse the compute and copy fields for eight image slots (two per
// word) and their sampler slots (three per word). Samplerless reads ignore the latter.
inline constexpr uint32_t kPushTextureCount = 8;
inline constexpr uint32_t kPushSamplerBits = 10;
static_assert(kTargetBindlessImages <= (1u << 16));
static_assert(kTargetBindlessSamplers <= (1u << kPushSamplerBits));

// Fixed record byte strides and stage limits.
inline constexpr uint32_t kPushConstantsSize = 64;
inline constexpr uint32_t kGraphicsPushConstantsSize = 80;
inline constexpr uint32_t kStageDataStride = 96;
inline constexpr uint32_t kBlockRefStride = 16;
inline constexpr uint32_t kTextureRecordStride = 48;
inline constexpr uint32_t kFetchRecordStride = 32;
inline constexpr uint32_t kStreamCaptureJobStride = 80;
inline constexpr uint32_t kConversionJobStride = 80;

inline constexpr uint32_t kMaxColorOutputs = 8;
// Up to eight distances, including user planes and any one-sided depth clip.
inline constexpr uint32_t kMaxClipDistances = 8;
inline constexpr uint32_t kMaxParams = 32;
inline constexpr uint32_t kMaxAttributes = 32;
inline constexpr uint32_t kMaxBlocks = 32;
inline constexpr uint32_t kMaxLoopWords = 32;
inline constexpr uint32_t kMaxTextureUnits = 16;
inline constexpr uint32_t kMaxSamplerUnits = 16;

// FetchRecord::format bit layout (bits 15..31 are zero).
inline constexpr uint32_t kFetchDataFormatShift = 0;
inline constexpr uint32_t kFetchDataFormatMask = 0x3Fu << kFetchDataFormatShift;
inline constexpr uint32_t kFetchNumFormatShift = 6;
inline constexpr uint32_t kFetchNumFormatMask = 0x3u << kFetchNumFormatShift;
inline constexpr uint32_t kFetchSignedBit = 1u << 8;
inline constexpr uint32_t kFetchEndianShift = 9;
inline constexpr uint32_t kFetchEndianMask = 0x3u << kFetchEndianShift;
inline constexpr uint32_t kFetchEndianEnableBit = 1u << 11;
inline constexpr uint32_t kFetchIndexModeShift = 12;
inline constexpr uint32_t kFetchIndexModeMask = 0x3u << kFetchIndexModeShift;
// SRF_MODE_ALL NO_ZERO: signed normalized lanes read (2x+1)/(2^n-1).
inline constexpr uint32_t kFetchSrfNoZeroBit = 1u << 14;
// What the fetch adds to its index, a FetchIndexOffset.
inline constexpr uint32_t kFetchIndexOffsetShift = 15;
inline constexpr uint32_t kFetchIndexOffsetMask = 0x3u << kFetchIndexOffsetShift;
inline constexpr uint32_t kFetchValidBitsMask = 0x1FFFFu;

// FetchRecord::selectors bit layout (4 x 3-bit component selectors, bits 12..31 are zero).
inline constexpr uint32_t kFetchSelectorWidth = 3;
inline constexpr uint32_t kFetchSelectorMask = 0x7u;
inline constexpr uint32_t kFetchSelectorsValidMask = 0xFFFu;

// Integer vs floating-point representation of constant one in vertex attribute lanes.
inline constexpr uint32_t kLaneOneFloatBits = 0x3F800000u;
inline constexpr uint32_t kLaneOneIntBits = 0x00000001u;

enum class FetchNumFormat : uint32_t {
    Normalized = 0,
    Integer = 1,
    Scaled = 2,
};

enum class IndexMode : uint32_t {
    Vertex = 0,
    InstanceDivided = 1,
    InstanceStart = 2,
    Missing = 3,
};

// Natural adds the base vertex to a vertex index and the start instance to an instance index.
enum class FetchIndexOffset : uint32_t {
    Natural = 0,
    BaseVertex = 1,
    StartInstance = 2,
    None = 3,
};

enum class FetchSelector : uint32_t {
    X = 0,
    Y = 1,
    Z = 2,
    W = 3,
    Zero = 4,
    One = 5,
};

// How a vertex fetch decodes each lane. Zero supplies a zero before number conversion.
enum class FetchLaneKind : uint32_t {
    Int = 0,
    Half = 1,
    UFloat = 2,
    Zero = 3,
};

// Vertex fetch layout of a data format, packed for shader lookup. Lanes sit back to back from bit 0
// of the swapped element. Bits 0-19: four 5-bit (width - 1); 20-21: lanes - 1; 22-23: FetchLaneKind;
// 24-28: element bytes, 0 for formats the fetch leaves unsupported; 29-30: the xor mask of the
// format's own big-endian byte order; 31: w reads one instead of repeating x.
inline constexpr uint32_t kFetchDescLanesShift = 20;
inline constexpr uint32_t kFetchDescKindShift = 22;
inline constexpr uint32_t kFetchDescBytesShift = 24;
inline constexpr uint32_t kFetchDescSwapShift = 29;
inline constexpr uint32_t kFetchDescOneW = 1u << 31;

inline constexpr std::array<uint32_t, 64> kFetchFormatDescs = [] {
    std::array<uint32_t, 64> t{};
    auto set = [&](uint32_t format, std::array<uint32_t, 4> widths, uint32_t lanes, FetchLaneKind kind,
                   uint32_t bytes, uint32_t unit) {
        uint32_t desc = 0;
        for (uint32_t k = 0; k < 4; ++k) desc |= ((k < lanes ? widths[k] : 1u) - 1u) << (5u * k);
        t[format] = desc | (lanes - 1u) << kFetchDescLanesShift | static_cast<uint32_t>(kind) << kFetchDescKindShift |
                    bytes << kFetchDescBytesShift | (unit - 1u) << kFetchDescSwapShift;
    };
    using enum FetchLaneKind;
    // Depth pairs and these reserved encodings return zero words regardless of number conversion.
    for (uint32_t format : {0x00, 0x04, 0x11, 0x12, 0x13, 0x14, 0x21, 0x24,
                            0x36, 0x37, 0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0x3F})
        set(format, {32}, 1, Zero, 4, 4);
    set(0x01, {8}, 1, Int, 1, 1);
    set(0x02, {4, 4}, 2, Int, 1, 1);
    set(0x03, {8}, 1, Zero, 1, 1);
    set(0x05, {16}, 1, Int, 2, 2);
    set(0x06, {16}, 1, Half, 2, 2);
    set(0x07, {8, 8}, 2, Int, 2, 1);
    set(0x08, {5, 6, 5}, 3, Int, 2, 2);
    set(0x09, {5, 5, 6}, 3, Int, 2, 2);
    set(0x0A, {5, 5, 5, 1}, 4, Int, 2, 2);
    set(0x0B, {4, 4, 4, 4}, 4, Int, 2, 2);
    set(0x0C, {1, 5, 5, 5}, 4, Int, 2, 2);
    // 32-bit components pass their bits through in every number format.
    set(0x0D, {32}, 1, Int, 4, 4);
    set(0x0E, {32}, 1, Int, 4, 4);
    set(0x0F, {16, 16}, 2, Int, 4, 2);
    set(0x10, {16, 16}, 2, Half, 4, 2);
    set(0x15, {8}, 1, Zero, 4, 4);
    set(0x16, {11, 11, 10}, 3, UFloat, 4, 4);
    set(0x17, {8}, 1, Zero, 4, 4);
    set(0x18, {10, 11, 11}, 3, UFloat, 4, 4);
    set(0x19, {10, 10, 10, 2}, 4, Int, 4, 4);
    set(0x1A, {8, 8, 8, 8}, 4, Int, 4, 1);
    set(0x1B, {2, 10, 10, 10}, 4, Int, 4, 4);
    set(0x1D, {32, 32}, 2, Int, 8, 4);
    set(0x1E, {32, 32}, 2, Int, 8, 4);
    set(0x1F, {16, 16, 16, 16}, 4, Int, 8, 2);
    set(0x20, {16, 16, 16, 16}, 4, Half, 8, 2);
    set(0x22, {32, 32, 32, 32}, 4, Int, 16, 4);
    set(0x23, {32, 32, 32, 32}, 4, Int, 16, 4);
    set(0x25, {1}, 1, Int, 4, 4);
    set(0x26, {1}, 1, Int, 4, 4);
    set(0x2B, {9, 9, 9}, 3, UFloat, 4, 4);
    // Undefined on the console. Keep the old reads, with w at one.
    set(0x2C, {8, 8, 8}, 3, Int, 3, 1);
    set(0x2D, {16, 16, 16}, 3, Int, 6, 2);
    set(0x2E, {16, 16, 16}, 3, Half, 6, 2);
    for (uint32_t format : {0x2Cu, 0x2Du, 0x2Eu}) t[format] |= kFetchDescOneW;
    set(0x2F, {32, 32, 32}, 3, Int, 12, 4);
    set(0x30, {32, 32, 32}, 3, Int, 12, 4);
    return t;
}();

inline constexpr uint32_t kFetchZeroWords = kFetchFormatDescs[0x11];

struct FetchFormatDesc {
    std::array<uint32_t, 4> widths{}, shifts{};
    uint32_t lanes = 0, bytes = 0, swap = 0;
    FetchLaneKind kind{};
};

inline constexpr FetchFormatDesc fetch_format_desc(uint32_t data_format) {
    const uint32_t d = kFetchFormatDescs[data_format & 0x3Fu];
    FetchFormatDesc desc;
    uint32_t shift = 0;
    for (uint32_t k = 0; k < 4; ++k) {
        desc.widths[k] = ((d >> (5u * k)) & 31u) + 1u;
        desc.shifts[k] = shift;
        shift += desc.widths[k];
    }
    desc.lanes = ((d >> kFetchDescLanesShift) & 3u) + 1u;
    desc.kind = static_cast<FetchLaneKind>((d >> kFetchDescKindShift) & 3u);
    desc.bytes = (d >> kFetchDescBytesShift) & 31u;
    desc.swap = (d >> kFetchDescSwapShift) & 3u;
    return desc;
}

enum class ViewDim : uint8_t {
    D2 = 0,
    D2Array = 1,
    Cube = 2,
    D3 = 3,
    CubeArray = 4,
};

enum class NumericClass : uint8_t {
    Float = 0,
    SInt = 1,
    UInt = 2,
};

enum class ViewAspect : uint8_t {
    Color = 0,
    Depth = 1,
    Stencil = 2,
};

enum class InterpolationMode : uint8_t {
    Perspective = 0,
    Flat = 1,
    Linear = 2,
    PerspectiveCentroid = 3,
    LinearCentroid = 4,
    PerspectiveSample = 5,
    LinearSample = 6,
};

enum class KernelId : uint32_t {
    StreamCapture = 1,
    DetileToLinear = 2,
    TileFromLinear = 3,
    BcDecode = 4,
    ColorConvert = 5,
    DepthStencilConvert = 6,
};

enum class GplSubset : uint8_t {
    VertexInput = 0,
    PreRasterization = 1,
    FragmentShader = 2,
    FragmentOutput = 3,
};

inline constexpr uint32_t pack_fetch_format(uint32_t data_format, FetchNumFormat num_format, bool is_signed,
                                            uint32_t endian_mode, bool fetch_endian, IndexMode index_mode,
                                            bool srf_no_zero = false,
                                            FetchIndexOffset index_offset = FetchIndexOffset::Natural) {
    return ((data_format & 0x3Fu) << kFetchDataFormatShift) |
           ((static_cast<uint32_t>(num_format) & 0x3u) << kFetchNumFormatShift) |
           (is_signed ? kFetchSignedBit : 0u) |
           ((endian_mode & 0x3u) << kFetchEndianShift) |
           (fetch_endian ? kFetchEndianEnableBit : 0u) |
           ((static_cast<uint32_t>(index_mode) & 0x3u) << kFetchIndexModeShift) |
           (srf_no_zero ? kFetchSrfNoZeroBit : 0u) |
           (static_cast<uint32_t>(index_offset) << kFetchIndexOffsetShift);
}

inline constexpr uint32_t normalize_fetch_selector(uint32_t raw) {
    uint32_t v = raw & kFetchSelectorMask;
    return v >= 6u ? static_cast<uint32_t>(FetchSelector::One) : v;
}

inline constexpr uint32_t pack_fetch_selectors(uint32_t s0, uint32_t s1, uint32_t s2, uint32_t s3) {
    return (normalize_fetch_selector(s0) << 0) |
           (normalize_fetch_selector(s1) << 3) |
           (normalize_fetch_selector(s2) << 6) |
           (normalize_fetch_selector(s3) << 9);
}

struct alignas(8) DeviceAddressWords {
    uint32_t lo = 0;
    uint32_t hi = 0;

    constexpr bool operator==(const DeviceAddressWords &) const = default;
};

inline constexpr DeviceAddressWords make_bda(uint64_t address) {
    return DeviceAddressWords{static_cast<uint32_t>(address & 0xFFFFFFFFull),
                              static_cast<uint32_t>(address >> 32)};
}

struct alignas(8) PushConstants {
    DeviceAddressWords vertex_stage{};
    DeviceAddressWords fragment_stage{};
    DeviceAddressWords compute_stage{};
    DeviceAddressWords fetch_records{};
    DeviceAddressWords job_records{};
    uint32_t fetch_record_count = 0;
    int32_t base_vertex = 0;
    uint32_t start_instance = 0;
    uint32_t copy_image_slot = 0;
    uint32_t reserved[2]{};
};

struct GraphicsPushConstants {
    PushConstants base{};
    DeviceAddressWords vs_alu_constants{};
    DeviceAddressWords ps_alu_constants{};
};

struct alignas(16) StageData {
    DeviceAddressWords alu_constants{};
    DeviceAddressWords blocks{};
    DeviceAddressWords textures{};
    DeviceAddressWords loops{};
    uint32_t alu_vector_count = 0;
    uint32_t bool_mask = 0;
    uint32_t step_rates[2]{};
    float alpha[4]{};
    // Vertex stage: the viewport transform. Fragment stage: xy scales gl_FragCoord to guest pixels.
    float viewport[4]{};
    // Vertex stage: one vec4 clip plane per clip distance, dotted with the guest clip-space position.
    DeviceAddressWords clip_planes{};
    uint32_t reserved[2]{};
};

struct alignas(16) BlockRef {
    DeviceAddressWords address{};
    uint32_t vector_count = 0;
    uint32_t reserved = 0;
};

// TextureRecord::map[2] bit: clamp a compare reference to [0, 1] before the compare.
inline constexpr uint32_t kTexMapClampDref = 1u << 8;
inline constexpr uint32_t kTexMapMinorAxis = 1u << 9;
// RESINFO reports zero for 1D and the visible slice count for 1D arrays, both backed by 2D views.
inline constexpr uint32_t kTexMap1D = 1u << 11;
inline constexpr uint32_t kTexMap1DSlicesShift = 16;
// TextureRecord::map[2] bits 12-15: the compare function plus one for software comparisons
// of color views or the border depth of an out-of-range array layer.
inline constexpr uint32_t kTexMapCompareShift = 12;
// TextureRecord::map[3] bits 8-10: the GATHER4 mode. 0 to 3 gather that view component; kTexGatherAverage
// returns the average of the four taps in each component, kTexGatherLinear their bilinear filter at the
// sample position and kTexGatherNearest the tap nearest to it.
inline constexpr uint32_t kTexMapGatherShift = 8;
inline constexpr uint32_t kTexMapPoint = 1u << 11;
inline constexpr uint32_t kTexMapLayerWrapShift = 12;
// Volumes have no gather mode. Keep all three axis masks below the signed bias at bits 20..31.
inline constexpr uint32_t kTexMapVolumeClampShift = 8;
inline constexpr uint32_t kTexMapVolumePointShift = 12;
inline constexpr uint32_t kTexMapVolumeMirrorShift = 15;
inline constexpr uint32_t kTexGatherAverage = 4;
inline constexpr uint32_t kTexGatherLinear = 5;
inline constexpr uint32_t kTexGatherNearest = 6;
// TextureRecord::map[1] bits 8-27: the sampler MIN_LOD and MAX_LOD in 1/64 steps, MAX_LOD equal to MIN_LOD
// without mip filtering. Used by soft borders, odd TEX offsets and GET_LOD.
inline constexpr uint32_t kTexMapLodLimitsShift = 8;
// map.w on 2D views, alongside the sampler's signed 12-bit bias at bits 20..31.
inline constexpr uint32_t kTexMapMipShift = 16;

struct alignas(16) TextureRecord {
    uint32_t image_slot = 0;
    uint32_t sampler_slot = kSamplerlessSlot;
    uint32_t reserved[2]{};
    uint32_t map[4]{};
    float border[4]{};
};

struct alignas(16) FetchRecord {
    DeviceAddressWords address{};
    uint32_t byte_length = 0;
    uint32_t stride = 0;
    uint32_t attribute_offset = 0;
    uint32_t divisor = 0;
    uint32_t format = 0;
    uint32_t selectors = 0;
};

// ConversionJobRecord::flags bits.
inline constexpr uint32_t kConvFlagSigned = 1u << 0;
inline constexpr uint32_t kConvFlagBppMask = 0xFFu;
inline constexpr uint32_t kConvFlagStencilMask = 0xFFu;
inline constexpr uint32_t kConvFlagDepthOrder = 1u << 8;
inline constexpr uint32_t kConvFlagPreserveStencil = 1u << 9;
inline constexpr uint32_t kConvFlagWriteDepth = 1u << 10;
inline constexpr uint32_t kConvFlagWriteStencil = 1u << 11;
// UnpackPacked writes RGBA32F instead of RGBA8.
inline constexpr uint32_t kConvFlagFloatOut = 1u << 12;
inline constexpr uint32_t kConvFlagRotateA2 = 1u << 13;
inline constexpr uint32_t kConvFlagSampleShift = 16u;
inline constexpr uint32_t kConvFlagSampleMask = 0xFFu << kConvFlagSampleShift;

// Versioned compute job records pointed to by PushConstants::job_records.
inline constexpr uint32_t kStreamCaptureJobVersion = 2;
struct alignas(16) StreamCaptureJobRecord {
    uint32_t kernel_id = static_cast<uint32_t>(KernelId::StreamCapture);
    uint32_t version = kStreamCaptureJobVersion;
    uint32_t vertex_count = 0;
    uint32_t input_words_per_vertex = 0;
    DeviceAddressWords inputs{};
    DeviceAddressWords capture{};
    uint32_t start[4]{};
    uint32_t stride[4]{};
    uint32_t active_mask = 0;
    // reserved[0] optionally points, in words from capture, to per-word write markers.
    uint32_t reserved[3]{};
};

inline constexpr uint32_t kConversionJobVersion = 2;
struct alignas(16) ConversionJobRecord {
    uint32_t kernel_id = static_cast<uint32_t>(KernelId::ColorConvert);
    uint32_t version = kConversionJobVersion;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t depth_or_slice = 0;
    uint32_t src_format = 0;
    uint32_t dst_format = 0;
    uint32_t flags = 0;
    uint32_t src_pitch = 0;
    uint32_t dst_pitch = 0;
    uint32_t tile_mode = 0;
    uint32_t swizzle = 0;
    uint32_t padded_height = 0;
    uint32_t tiled_slice_stride = 0;
    uint32_t src_byte_size = 0;
    uint32_t dst_byte_size = 0;
    DeviceAddressWords src_bda{};
    DeviceAddressWords dst_bda{};
};

// Compile-time ABI layout and encoding verification.
static_assert(std::numeric_limits<float>::is_iec559 && sizeof(float) == 4, "IEEE-754 binary32 float required");

static_assert(kShaderAbiVersion == 5);
static_assert(kBindlessSet == 0 && kBindlessImageBinding == 0 && kBindlessSamplerBinding == 1);
static_assert(kConversionSet == 1 && kConversionSourceBinding == 0 && kConversionDestBinding == 1);
static_assert(kSpecIdZRemap == 0 && kSpecIdZClamp == 1 && kSpecIdAlphaTest == 2 && kSpecIdSoftBorder == 3);
static_assert(kSamplerlessSlot == 0xFFFFFFFFu);

static_assert(kFetchDataFormatMask == 0x0000003Fu);
static_assert(kFetchNumFormatMask == 0x000000C0u);
static_assert(kFetchSignedBit == 0x00000100u);
static_assert(kFetchEndianMask == 0x00000600u);
static_assert(kFetchEndianEnableBit == 0x00000800u);
static_assert(kFetchIndexModeMask == 0x00003000u);
static_assert(kFetchSrfNoZeroBit == 0x00004000u);
static_assert(kFetchIndexOffsetMask == 0x00018000u);
static_assert(kFetchValidBitsMask == 0x0001FFFFu);
static_assert(kFetchSelectorsValidMask == 0x00000FFFu);

static_assert(static_cast<uint32_t>(FetchNumFormat::Normalized) == 0);
static_assert(static_cast<uint32_t>(FetchNumFormat::Integer) == 1);
static_assert(static_cast<uint32_t>(FetchNumFormat::Scaled) == 2);
static_assert(static_cast<uint32_t>(IndexMode::Vertex) == 0);
static_assert(static_cast<uint32_t>(IndexMode::InstanceDivided) == 1);
static_assert(static_cast<uint32_t>(IndexMode::InstanceStart) == 2);
static_assert(static_cast<uint32_t>(IndexMode::Missing) == 3);
static_assert(static_cast<uint32_t>(FetchSelector::X) == 0);
static_assert(static_cast<uint32_t>(FetchSelector::Y) == 1);
static_assert(static_cast<uint32_t>(FetchSelector::Z) == 2);
static_assert(static_cast<uint32_t>(FetchSelector::W) == 3);
static_assert(static_cast<uint32_t>(FetchSelector::Zero) == 4);
static_assert(static_cast<uint32_t>(FetchSelector::One) == 5);
static_assert(pack_fetch_selectors(0, 1, 6, 7) == (0u | (1u << 3) | (5u << 6) | (5u << 9)));

static_assert(std::is_standard_layout_v<DeviceAddressWords> && std::is_trivially_copyable_v<DeviceAddressWords>);
static_assert(sizeof(DeviceAddressWords) == 8 && alignof(DeviceAddressWords) == 8);
static_assert(offsetof(DeviceAddressWords, lo) == 0);
static_assert(offsetof(DeviceAddressWords, hi) == 4);

static_assert(std::is_standard_layout_v<PushConstants> && std::is_trivially_copyable_v<PushConstants>);
static_assert(sizeof(PushConstants) == kPushConstantsSize && alignof(PushConstants) == 8);
static_assert(offsetof(PushConstants, vertex_stage) == 0);
static_assert(offsetof(PushConstants, fragment_stage) == 8);
static_assert(offsetof(PushConstants, compute_stage) == 16);
static_assert(offsetof(PushConstants, fetch_records) == 24);
static_assert(offsetof(PushConstants, job_records) == 32);
static_assert(offsetof(PushConstants, fetch_record_count) == 40);
static_assert(offsetof(PushConstants, base_vertex) == 44);
static_assert(offsetof(PushConstants, start_instance) == 48);
static_assert(offsetof(PushConstants, copy_image_slot) == 52);
static_assert(offsetof(PushConstants, reserved) == 56);
static_assert(sizeof(PushConstants::reserved) == 8);
static_assert(std::is_standard_layout_v<GraphicsPushConstants> && std::is_trivially_copyable_v<GraphicsPushConstants>);
static_assert(sizeof(GraphicsPushConstants) == kGraphicsPushConstantsSize);
static_assert(offsetof(GraphicsPushConstants, base) == 0);
static_assert(offsetof(GraphicsPushConstants, vs_alu_constants) == 64);
static_assert(offsetof(GraphicsPushConstants, ps_alu_constants) == 72);

static_assert(std::is_standard_layout_v<StageData> && std::is_trivially_copyable_v<StageData>);
static_assert(sizeof(StageData) == kStageDataStride && alignof(StageData) == 16);
static_assert(offsetof(StageData, alu_constants) == 0);
static_assert(offsetof(StageData, blocks) == 8);
static_assert(offsetof(StageData, textures) == 16);
static_assert(offsetof(StageData, loops) == 24);
static_assert(offsetof(StageData, alu_vector_count) == 32);
static_assert(offsetof(StageData, bool_mask) == 36);
static_assert(offsetof(StageData, step_rates) == 40);
static_assert(sizeof(StageData::step_rates) == 8);
static_assert(offsetof(StageData, alpha) == 48);
static_assert(offsetof(StageData, viewport) == 64);
static_assert(offsetof(StageData, clip_planes) == 80);

static_assert(std::is_standard_layout_v<BlockRef> && std::is_trivially_copyable_v<BlockRef>);
static_assert(sizeof(BlockRef) == kBlockRefStride && alignof(BlockRef) == 16);
static_assert(offsetof(BlockRef, address) == 0);
static_assert(offsetof(BlockRef, vector_count) == 8);
static_assert(offsetof(BlockRef, reserved) == 12);

static_assert(std::is_standard_layout_v<TextureRecord> && std::is_trivially_copyable_v<TextureRecord>);
static_assert(sizeof(TextureRecord) == kTextureRecordStride && alignof(TextureRecord) == 16);
static_assert(offsetof(TextureRecord, image_slot) == 0);
static_assert(offsetof(TextureRecord, sampler_slot) == 4);
static_assert(offsetof(TextureRecord, reserved) == 8);
static_assert(sizeof(TextureRecord::reserved) == 8);
static_assert(offsetof(TextureRecord, map) == 16);
static_assert(offsetof(TextureRecord, border) == 32);

static_assert(std::is_standard_layout_v<FetchRecord> && std::is_trivially_copyable_v<FetchRecord>);
static_assert(sizeof(FetchRecord) == kFetchRecordStride && alignof(FetchRecord) == 16);
static_assert(offsetof(FetchRecord, address) == 0);
static_assert(offsetof(FetchRecord, byte_length) == 8);
static_assert(offsetof(FetchRecord, stride) == 12);
static_assert(offsetof(FetchRecord, attribute_offset) == 16);
static_assert(offsetof(FetchRecord, divisor) == 20);
static_assert(offsetof(FetchRecord, format) == 24);
static_assert(offsetof(FetchRecord, selectors) == 28);

static_assert(std::is_standard_layout_v<StreamCaptureJobRecord> && std::is_trivially_copyable_v<StreamCaptureJobRecord>);
static_assert(sizeof(StreamCaptureJobRecord) == kStreamCaptureJobStride && alignof(StreamCaptureJobRecord) == 16);
static_assert(offsetof(StreamCaptureJobRecord, kernel_id) == 0);
static_assert(offsetof(StreamCaptureJobRecord, version) == 4);
static_assert(offsetof(StreamCaptureJobRecord, vertex_count) == 8);
static_assert(offsetof(StreamCaptureJobRecord, input_words_per_vertex) == 12);
static_assert(offsetof(StreamCaptureJobRecord, inputs) == 16);
static_assert(offsetof(StreamCaptureJobRecord, capture) == 24);
static_assert(offsetof(StreamCaptureJobRecord, start) == 32);
static_assert(offsetof(StreamCaptureJobRecord, stride) == 48);
static_assert(offsetof(StreamCaptureJobRecord, active_mask) == 64);
static_assert(offsetof(StreamCaptureJobRecord, reserved) == 68);
static_assert(sizeof(StreamCaptureJobRecord::reserved) == 12);

static_assert(std::is_standard_layout_v<ConversionJobRecord> && std::is_trivially_copyable_v<ConversionJobRecord>);
static_assert(sizeof(ConversionJobRecord) == kConversionJobStride && alignof(ConversionJobRecord) == 16);
static_assert(offsetof(ConversionJobRecord, kernel_id) == 0);
static_assert(offsetof(ConversionJobRecord, version) == 4);
static_assert(offsetof(ConversionJobRecord, width) == 8);
static_assert(offsetof(ConversionJobRecord, height) == 12);
static_assert(offsetof(ConversionJobRecord, depth_or_slice) == 16);
static_assert(offsetof(ConversionJobRecord, src_format) == 20);
static_assert(offsetof(ConversionJobRecord, dst_format) == 24);
static_assert(offsetof(ConversionJobRecord, flags) == 28);
static_assert(offsetof(ConversionJobRecord, src_pitch) == 32);
static_assert(offsetof(ConversionJobRecord, dst_pitch) == 36);
static_assert(offsetof(ConversionJobRecord, tile_mode) == 40);
static_assert(offsetof(ConversionJobRecord, swizzle) == 44);
static_assert(offsetof(ConversionJobRecord, padded_height) == 48);
static_assert(offsetof(ConversionJobRecord, tiled_slice_stride) == 52);
static_assert(offsetof(ConversionJobRecord, src_byte_size) == 56);
static_assert(offsetof(ConversionJobRecord, dst_byte_size) == 60);
static_assert(offsetof(ConversionJobRecord, src_bda) == 64);
static_assert(offsetof(ConversionJobRecord, dst_bda) == 72);

// Host-side shader reflection and kernel recipes.
struct ViewClass {
    ViewDim dim = ViewDim::D2;
    NumericClass numeric = NumericClass::Float;
    ViewAspect aspect = ViewAspect::Color;
    bool msaa = false;
    bool cube_linear_gather = false;
    bool signed_rgb10 = false;
    bool unorm_shadow_rrrr = false;

    constexpr bool snorm_rgb10() const { return signed_rgb10 && numeric == NumericClass::Float; }
    constexpr bool decode_snorm_rgb10(unsigned op) const {
        return snorm_rgb10() && (op == 3 || (op >= 0x10 && op <= 0x17));
    }
    constexpr bool gradient_lod() const {
        return dim == ViewDim::D2 || dim == ViewDim::D2Array || dim == ViewDim::D3 || dim == ViewDim::Cube;
    }

    constexpr bool operator==(const ViewClass &) const = default;

    constexpr bool is_cube() const { return dim == ViewDim::Cube || dim == ViewDim::CubeArray; }
    constexpr ViewClass instruction_view(uint32_t op) const {
        auto view = *this;
        // LD addresses a cube by integer X, Y and face, without direction projection.
        if (op == 0x03 && dim == ViewDim::Cube) view.dim = ViewDim::D2Array;
        return view;
    }

    constexpr bool is_valid() const {
        if (msaa && dim != ViewDim::D2 && dim != ViewDim::D2Array) return false;
        if (aspect == ViewAspect::Stencil && numeric != NumericClass::UInt) return false;
        if (aspect == ViewAspect::Depth && numeric != NumericClass::Float) return false;
        return true;
    }

    constexpr uint32_t pack() const {
        return uint32_t(dim) | (uint32_t(numeric) << 3) | (uint32_t(aspect) << 5) |
               (uint32_t(msaa) << 7) | (uint32_t(cube_linear_gather) << 8) | (uint32_t(signed_rgb10) << 9) |
               (uint32_t(unorm_shadow_rrrr) << 10);
    }
};

struct VaryingDesc {
    uint32_t param = 0;
    uint32_t semantic = 0;
    uint32_t location = 0;

    constexpr bool operator==(const VaryingDesc &) const = default;
};

struct PsInputDesc {
    uint32_t semantic = 0;
    uint32_t location = 0;
    NumericClass numeric = NumericClass::Float;
    InterpolationMode interpolation = InterpolationMode::Perspective;

    constexpr bool operator==(const PsInputDesc &) const = default;
};

struct TextureUseDesc {
    uint32_t record_index = 0;
    uint32_t texture_unit = 0;
    uint32_t sampler_unit = kSamplerlessSlot;
    ViewClass view_class{};
    bool comparison = false;
    bool non_uniform = false;
    bool native_texels = false;
    bool gather = false;
    // An odd TEX offset reads the sampled level's size, which depends on the sampler LOD limits.
    bool half_offset = false;
    // RESINFO reads whether the guest texture is 1D from the record.
    bool size_query = false;
    bool level_zero_only = true;
    uint8_t texel_axes = 0;
    bool lod_query = false;
    bool implicit_lod_2d = false;
    bool explicit_volume_lod = false;

    constexpr bool samplerless() const { return sampler_unit == kSamplerlessSlot; }
    constexpr bool operator==(const TextureUseDesc &) const = default;
};

struct OutputDesc {
    uint32_t guest_cb_slot = 0;
    uint32_t location = 0;
    uint32_t index = 0;
    NumericClass numeric = NumericClass::Float;

    constexpr bool operator==(const OutputDesc &) const = default;
};

struct StageCapabilities {
    uint32_t alu_vector_count = 0;
    uint32_t working_registers = 1;
    uint32_t block_mask = 0;
    uint32_t stream_mask = 0;
    uint32_t block_entries[kMaxBlocks]{};
    uint32_t declared_varying_components = 0;
    uint32_t built_in_components = 0;
    bool uses_alu_constants = false;
    bool uses_flow_constants = false;
    bool uses_ring_read = false;
    bool uses_vertex_id = false;
    bool uses_instance_id = false;
    bool uses_frag_coord = false;
    bool uses_front_face = false;
    bool uses_frag_depth = false;
    bool uses_discard = false;
    bool uses_sample_shading = false;
    bool uses_dual_source_blend = false;
    bool uses_non_uniform_indexing = false;
    bool uses_clip_distance = false;
    bool uses_alpha_test = false;

    bool operator==(const StageCapabilities &) const = default;
};

struct InlineBlocks {
    uint32_t mask{}, vectors{};
};

// Pack static blocks after StageData in bank order. Indexed and loop reads
// reflect the full 4096 vectors and keep their checked BlockRef entries.
inline InlineBlocks inline_blocks(const StageCapabilities &caps) {
    constexpr uint32_t limit = 256;
    if (!caps.block_mask || caps.uses_ring_read) return {};
    InlineBlocks layout{};
    for (uint32_t i = 0; i < kMaxBlocks; ++i) {
        if (!(caps.block_mask & (1u << i))) continue;
        const auto entries = caps.block_entries[i];
        if (entries == 4096) continue;
        if (!entries || entries > limit-layout.vectors) return {};
        layout.mask |= 1u << i;
        layout.vectors += entries;
    }
    return layout;
}

// Fetch records after the semantic inputs are indexed by VS instructions.
struct VertexFetch {
    uint32_t buffer{}, format{}, offset{};
    bool no_stride{};
    bool operator==(const VertexFetch &) const = default;
};

struct VsReflection {
    uint32_t abi_version = kShaderAbiVersion;
    std::vector<uint32_t> attribute_semantics;
    std::vector<VertexFetch> vertex_fetches;
    std::vector<VaryingDesc> varyings;
    std::vector<TextureUseDesc> textures;
    StageCapabilities caps{};

    std::optional<uint32_t> find_location(uint32_t semantic) const {
        for (const auto &v : varyings) {
            if (v.semantic == semantic) return v.location;
        }
        return std::nullopt;
    }

    void serialize(std::vector<uint32_t> &out) const;
    bool operator==(const VsReflection &) const = default;
};

struct PsReflection {
    uint32_t abi_version = kShaderAbiVersion;
    std::vector<PsInputDesc> inputs;
    std::vector<OutputDesc> outputs;
    std::vector<TextureUseDesc> textures;
    StageCapabilities caps{};

    uint32_t attachment_count() const {
        uint32_t count = 0;
        for (const auto &o : outputs) count = std::max(count, o.location + 1);
        return count;
    }

    void serialize(std::vector<uint32_t> &out) const;
    bool operator==(const PsReflection &) const = default;
};

struct KernelBufferRange {
    uint32_t slot = 0;
    uint64_t offset_bytes = 0;
    uint64_t size_bytes = 0;
    bool write = false;

    constexpr bool operator==(const KernelBufferRange &) const = default;
};

struct KernelPublicationRange {
    uint32_t stream_index = 0;
    uint32_t buffer_slot = 1;
    uint64_t capture_offset_bytes = 0;
    uint64_t size_bytes = 0;
    uint64_t guest_address = 0;
    uint64_t cursor_offset_words = 0;
    uint64_t cursor_delta_words = 0;
    bool invalidate_textures = true;

    constexpr bool operator==(const KernelPublicationRange &) const = default;
};

struct KernelSet1Binding {
    uint32_t binding = 0;
    bool used = false;
    bool is_storage = false;
    ViewClass view_class{};
    uint32_t vk_format = 0; // Numeric VkFormat value when is_storage is true.

    constexpr bool operator==(const KernelSet1Binding &) const = default;
};

struct KernelRecipe {
    uint32_t abi_version = kShaderAbiVersion;
    KernelId kernel_id = KernelId::ColorConvert;
    uint32_t record_version = 1;
    uint32_t record_size = 0;
    uint32_t active_stream_mask = 0;
    std::array<uint32_t, 3> workgroup_size{1, 1, 1};
    std::array<uint32_t, 3> group_count{1, 1, 1};
    bool uses_bindless_set0 = false;
    std::array<KernelSet1Binding, 2> set1_bindings{};
    std::vector<TextureUseDesc> textures;
    std::vector<KernelBufferRange> buffer_ranges;
    std::vector<KernelPublicationRange> publication_ranges;
    std::vector<uint32_t> spirv;
    std::string error;

    void serialize(std::vector<uint32_t> &out) const;
    bool operator==(const KernelRecipe &) const = default;
};

enum class ShaderOptLevel : uint8_t {
    Zero = 0,
    Performance = 1,
    Size = 2,
};

enum class SpirvEmitter : uint8_t {
    Shaderc = 0,
    Direct = 1,
};

struct FetchLayout {
    uint32_t format{}, selectors{};
    constexpr bool operator==(const FetchLayout &) const = default;
};

enum class TextureBinding : uint8_t { Records, PackedSlots, PushDescriptors };
enum class RegisterBinding : uint8_t { Checked, Stage, Push };

struct StageCompileOptions {
    uint32_t abi_version = kShaderAbiVersion;
    ShaderOptLevel opt_level = ShaderOptLevel::Zero;
    SpirvEmitter emitter = SpirvEmitter::Shaderc;
    bool use_demote = false;
    bool omit_soft_border = false;
    bool minor_axis = false;
    TextureBinding texture_binding = TextureBinding::Records;
    RegisterBinding register_binding = RegisterBinding::Checked;
    bool inline_blocks = false;
    // Plain IEEE multiplies instead of R700's 0 * x = 0 rule (RECOMP_LATTE_FAST_MATH).
    bool fast_math = false;
    // The console's MULADD and DOT4 rounding instead of the driver's multiply-add and dot product
    // (RECOMP_LATTE_EXACT_MULADD).
    bool exact_muladd = false;
    // Per-instruction NaN rules, for devices with shaderFloatControls2. Multiplies then need one float test
    // for the 0 * x = 0 rule.
    bool float_controls2 = false;
    // Coarse derivatives as the fine derivative of the quad's first invocation, for devices whose
    // fragment stage has quad subgroup operations.
    bool quad_derivatives = false;
    // Clip distances the vertex stage writes. With fragment_clip they reach the fragment stage as
    // varyings after the guest's, which discards a fragment with any negative distance.
    uint32_t clip_distances = 0;
    bool fragment_clip = false;
    std::vector<FetchLayout> fetch_formats;

    void serialize(std::vector<uint32_t> &out) const;
    constexpr bool operator==(const StageCompileOptions &) const = default;
};

// Versioned GPL shader-stage keys (Plan: "Specialization and pipeline libraries").
struct VertexInputGplKey {
    uint32_t abi_version = kShaderAbiVersion;
    uint32_t primitive_topology_class = 0; // 0=unrestricted, 1=points, 2=lines, 3=triangles
    uint32_t primitive_restart_enable = 0;
    uint32_t dynamic_state_mask = 0;

    void serialize(std::vector<uint32_t> &out) const;
    bool operator==(const VertexInputGplKey &) const = default;
};

struct PreRasterGplKey {
    uint32_t abi_version = kShaderAbiVersion;
    std::array<uint32_t, 8> vs_hash{};
    uint32_t spec_z_remap = 0;
    uint32_t spec_z_clamp = 0;
    uint32_t spec_soft_border = 0;
    uint32_t view_mask = 0;
    uint32_t dynamic_state_mask = 0;
    uint32_t static_cull_mode = 0;
    uint32_t static_front_face = 0;
    uint32_t static_polygon_mode = 0;
    uint32_t static_depth_clamp = 0;
    uint32_t static_depth_bias_enable = 0;
    uint32_t static_rasterizer_discard = 0;
    uint32_t static_provoking_last = 0;
    float static_line_width = 1.0f;
    std::vector<VaryingDesc> varyings;

    void serialize(std::vector<uint32_t> &out) const;
    bool operator==(const PreRasterGplKey &) const = default;
};

struct FragmentShaderGplKey {
    uint32_t abi_version = kShaderAbiVersion;
    std::array<uint32_t, 8> ps_hash{};
    uint32_t spec_alpha_test = 0;
    uint32_t spec_soft_border = 0;
    uint32_t view_mask = 0;
    uint32_t dynamic_state_mask = 0;
    uint32_t depth_stencil_state_bits = 0;
    uint32_t multisample_samples = 0; // Non-zero only when sample shading is enabled.
    uint32_t sample_shading_bits = 0; // Bit 1: alpha to coverage, kept only with sample shading.
    std::vector<PsInputDesc> inputs;
    std::vector<OutputDesc> outputs;

    void serialize(std::vector<uint32_t> &out) const;
    bool operator==(const FragmentShaderGplKey &) const = default;
};

struct FragmentOutputAttachmentKey {
    uint32_t vk_format = 0;
    uint32_t write_mask = 0;
    uint32_t blend_enable = 0;
    std::array<uint32_t, 6> blend_ops{};

    constexpr bool operator==(const FragmentOutputAttachmentKey &) const = default;
};

struct FragmentOutputGplKey {
    uint32_t abi_version = kShaderAbiVersion;
    uint32_t dynamic_state_mask = 0;
    uint32_t sample_count = 1;
    uint32_t sample_shading_enable = 0;
    float min_sample_shading = 0.0f;
    uint32_t alpha_to_coverage = 0;
    uint32_t logic_op_enable = 0;
    uint32_t logic_op = 0;
    uint32_t color_attachment_count = 0;
    std::array<FragmentOutputAttachmentKey, kMaxColorOutputs> color_attachments{};
    uint32_t depth_format = 0;
    uint32_t stencil_format = 0;
    std::vector<OutputDesc> outputs;

    void serialize(std::vector<uint32_t> &out) const;
    bool operator==(const FragmentOutputGplKey &) const = default;
};

struct GplPairCompatibility {
    bool interface_valid = false;
    bool gpl_linkable = false;
    bool needs_monolithic_for_interpolation = false;
    std::string diagnostic;
};

inline void append_u32(std::vector<uint32_t> &out, uint32_t v) { out.push_back(v); }

inline void append_u64(std::vector<uint32_t> &out, uint64_t v) {
    out.push_back(static_cast<uint32_t>(v & 0xFFFFFFFFull));
    out.push_back(static_cast<uint32_t>(v >> 32));
}

inline void append_caps(std::vector<uint32_t> &out, const StageCapabilities &c) {
    append_u32(out, c.alu_vector_count);
    append_u32(out, c.working_registers);
    append_u32(out, c.block_mask);
    append_u32(out, c.stream_mask);
    for (uint32_t e : c.block_entries) append_u32(out, e);
    append_u32(out, c.declared_varying_components);
    append_u32(out, c.built_in_components);
    uint32_t flags = (c.uses_alu_constants ? 1u << 0 : 0u) |
                     (c.uses_flow_constants ? 1u << 1 : 0u) |
                     (c.uses_ring_read ? 1u << 2 : 0u) |
                     (c.uses_vertex_id ? 1u << 3 : 0u) |
                     (c.uses_instance_id ? 1u << 4 : 0u) |
                     (c.uses_frag_coord ? 1u << 5 : 0u) |
                     (c.uses_frag_depth ? 1u << 6 : 0u) |
                     (c.uses_discard ? 1u << 7 : 0u) |
                     (c.uses_sample_shading ? 1u << 8 : 0u) |
                     (c.uses_dual_source_blend ? 1u << 9 : 0u) |
                     (c.uses_non_uniform_indexing ? 1u << 10 : 0u) |
                     (c.uses_clip_distance ? 1u << 11 : 0u) |
                     (c.uses_alpha_test ? 1u << 12 : 0u) |
                     (c.uses_front_face ? 1u << 13 : 0u);
    append_u32(out, flags);
}

inline void append_textures(std::vector<uint32_t> &out, const std::vector<TextureUseDesc> &textures) {
    append_u32(out, static_cast<uint32_t>(textures.size()));
    for (const auto &t : textures) {
        append_u32(out, t.record_index);
        append_u32(out, t.texture_unit);
        append_u32(out, t.sampler_unit);
        append_u32(out, t.view_class.pack());
        append_u32(out, (t.comparison ? 1u : 0u) | (t.non_uniform ? 2u : 0u) | (t.native_texels ? 4u : 0u) | (t.gather ? 8u : 0u) |
                       (t.half_offset ? 16u : 0u) | (t.size_query ? 32u : 0u) |
                       (t.implicit_lod_2d ? 64u : 0u) | (t.level_zero_only ? 128u : 0u) |
                       (uint32_t(t.texel_axes) << 8) | (t.lod_query ? 1u << 16 : 0u) | (t.explicit_volume_lod ? 1u << 17 : 0u));
    }
}

inline void VsReflection::serialize(std::vector<uint32_t> &out) const {
    append_u32(out, abi_version);
    append_u32(out, static_cast<uint32_t>(attribute_semantics.size()));
    for (uint32_t s : attribute_semantics) append_u32(out, s);
    if (!vertex_fetches.empty()) {
        append_u32(out, 0x80000000u | uint32_t(vertex_fetches.size()));
        for (const auto &f : vertex_fetches) {
            append_u32(out, f.buffer);
            append_u32(out, f.format);
            append_u32(out, f.offset | (uint32_t(f.no_stride) << 16));
        }
    }
    append_u32(out, static_cast<uint32_t>(varyings.size()));
    for (const auto &v : varyings) {
        append_u32(out, v.param);
        append_u32(out, v.semantic);
        append_u32(out, v.location);
    }
    append_textures(out, textures);
    append_caps(out, caps);
}

inline void PsReflection::serialize(std::vector<uint32_t> &out) const {
    append_u32(out, abi_version);
    append_u32(out, static_cast<uint32_t>(inputs.size()));
    for (const auto &in : inputs) {
        append_u32(out, in.semantic);
        append_u32(out, in.location);
        append_u32(out, static_cast<uint32_t>(in.numeric));
        append_u32(out, static_cast<uint32_t>(in.interpolation));
    }
    append_u32(out, static_cast<uint32_t>(outputs.size()));
    for (const auto &o : outputs) {
        append_u32(out, o.guest_cb_slot);
        append_u32(out, o.location);
        append_u32(out, o.index);
        append_u32(out, static_cast<uint32_t>(o.numeric));
    }
    append_textures(out, textures);
    append_caps(out, caps);
}

inline void KernelRecipe::serialize(std::vector<uint32_t> &out) const {
    append_u32(out, abi_version);
    append_u32(out, static_cast<uint32_t>(kernel_id));
    append_u32(out, record_version);
    append_u32(out, record_size);
    append_u32(out, active_stream_mask);
    for (uint32_t w : workgroup_size) append_u32(out, w);
    for (uint32_t g : group_count) append_u32(out, g);
    append_u32(out, uses_bindless_set0 ? 1u : 0u);
    for (const auto &b : set1_bindings) {
        append_u32(out, b.binding);
        append_u32(out, (b.used ? 1u : 0u) | (b.is_storage ? 2u : 0u));
        append_u32(out, b.view_class.pack());
        append_u32(out, b.vk_format);
    }
    append_textures(out, textures);
    append_u32(out, static_cast<uint32_t>(buffer_ranges.size()));
    for (const auto &r : buffer_ranges) {
        append_u32(out, r.slot);
        append_u64(out, r.offset_bytes);
        append_u64(out, r.size_bytes);
        append_u32(out, r.write ? 1u : 0u);
    }
    append_u32(out, static_cast<uint32_t>(publication_ranges.size()));
    for (const auto &p : publication_ranges) {
        append_u32(out, p.stream_index);
        append_u32(out, p.buffer_slot);
        append_u64(out, p.capture_offset_bytes);
        append_u64(out, p.size_bytes);
        append_u64(out, p.guest_address);
        append_u64(out, p.cursor_offset_words);
        append_u64(out, p.cursor_delta_words);
        append_u32(out, p.invalidate_textures ? 1u : 0u);
    }
}

inline void StageCompileOptions::serialize(std::vector<uint32_t> &out) const {
    append_u32(out, abi_version);
    append_u32(out, static_cast<uint32_t>(opt_level));
    append_u32(out, static_cast<uint32_t>(emitter));
    const uint32_t flags = (use_demote ? 1u : 0u) | (omit_soft_border ? 2u : 0u) | (!fetch_formats.empty() ? 4u : 0u) |
                           (fast_math ? 8u : 0u) | (texture_binding == TextureBinding::PackedSlots ? 16u : 0u) |
                           (inline_blocks ? 32u : 0u) | (texture_binding == TextureBinding::PushDescriptors ? 64u : 0u) |
                           (uint32_t(register_binding) << 7) | (fragment_clip ? 1u << 9 : 0u) |
                           (clip_distances << 10) | (exact_muladd ? 1u << 16 : 0u) |
                           (quad_derivatives ? 1u << 18 : 0u) | (minor_axis ? 1u << 19 : 0u) |
                           (float_controls2 ? 1u << 20 : 0u);
    if (flags) append_u32(out, flags);
    if (!fetch_formats.empty()) {
        append_u32(out, uint32_t(fetch_formats.size()));
        for (const auto &fetch : fetch_formats) {
            append_u32(out, fetch.format);
            append_u32(out, fetch.selectors);
        }
    }
}

inline void VertexInputGplKey::serialize(std::vector<uint32_t> &out) const {
    append_u32(out, abi_version);
    append_u32(out, static_cast<uint32_t>(GplSubset::VertexInput));
    append_u32(out, primitive_topology_class);
    append_u32(out, primitive_restart_enable);
    append_u32(out, dynamic_state_mask);
}

inline void PreRasterGplKey::serialize(std::vector<uint32_t> &out) const {
    append_u32(out, abi_version);
    append_u32(out, static_cast<uint32_t>(GplSubset::PreRasterization));
    for (uint32_t w : vs_hash) append_u32(out, w);
    append_u32(out, spec_z_remap);
    append_u32(out, spec_z_clamp);
    append_u32(out, spec_soft_border);
    append_u32(out, view_mask);
    append_u32(out, dynamic_state_mask);
    append_u32(out, static_cull_mode);
    append_u32(out, static_front_face);
    append_u32(out, static_polygon_mode);
    append_u32(out, static_depth_clamp);
    append_u32(out, static_depth_bias_enable);
    append_u32(out, static_rasterizer_discard);
    append_u32(out, static_provoking_last);
    uint32_t lw = 0;
    std::memcpy(&lw, &static_line_width, sizeof(lw));
    append_u32(out, lw);
    append_u32(out, static_cast<uint32_t>(varyings.size()));
    for (const auto &v : varyings) {
        append_u32(out, v.param);
        append_u32(out, v.semantic);
        append_u32(out, v.location);
    }
}

inline void FragmentShaderGplKey::serialize(std::vector<uint32_t> &out) const {
    append_u32(out, abi_version);
    append_u32(out, static_cast<uint32_t>(GplSubset::FragmentShader));
    for (uint32_t w : ps_hash) append_u32(out, w);
    append_u32(out, spec_alpha_test);
    append_u32(out, spec_soft_border);
    append_u32(out, view_mask);
    append_u32(out, dynamic_state_mask);
    append_u32(out, depth_stencil_state_bits);
    append_u32(out, multisample_samples);
    append_u32(out, sample_shading_bits);
    append_u32(out, static_cast<uint32_t>(inputs.size()));
    for (const auto &in : inputs) {
        append_u32(out, in.semantic);
        append_u32(out, in.location);
        append_u32(out, static_cast<uint32_t>(in.numeric));
        append_u32(out, static_cast<uint32_t>(in.interpolation));
    }
    append_u32(out, static_cast<uint32_t>(outputs.size()));
    for (const auto &o : outputs) {
        append_u32(out, o.guest_cb_slot);
        append_u32(out, o.location);
        append_u32(out, o.index);
        append_u32(out, static_cast<uint32_t>(o.numeric));
    }
}

inline void FragmentOutputGplKey::serialize(std::vector<uint32_t> &out) const {
    append_u32(out, abi_version);
    append_u32(out, static_cast<uint32_t>(GplSubset::FragmentOutput));
    append_u32(out, dynamic_state_mask);
    append_u32(out, sample_count);
    append_u32(out, sample_shading_enable);
    uint32_t mss = 0;
    std::memcpy(&mss, &min_sample_shading, sizeof(mss));
    append_u32(out, mss);
    append_u32(out, alpha_to_coverage);
    append_u32(out, logic_op_enable);
    append_u32(out, logic_op);
    append_u32(out, color_attachment_count);
    uint32_t count = std::min<uint32_t>(color_attachment_count, kMaxColorOutputs);
    for (uint32_t i = 0; i < count; ++i) {
        const auto &a = color_attachments[i];
        append_u32(out, a.vk_format);
        append_u32(out, a.write_mask);
        append_u32(out, a.blend_enable);
        for (uint32_t op : a.blend_ops) append_u32(out, op);
    }
    append_u32(out, depth_format);
    append_u32(out, stencil_format);
    append_u32(out, static_cast<uint32_t>(outputs.size()));
    for (const auto &o : outputs) {
        append_u32(out, o.guest_cb_slot);
        append_u32(out, o.location);
        append_u32(out, o.index);
        append_u32(out, static_cast<uint32_t>(o.numeric));
    }
}

} // namespace gx2::abi
